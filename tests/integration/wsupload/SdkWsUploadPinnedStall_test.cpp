/**
 * @file SdkWsUploadPinnedStall_test.cpp
 * @brief SDK-6775 silent-server and watchdog cells of restored (pinned) WS uploads
 *        (SdkWsUploadPinnedStallTest).
 *
 * A restored upload keeps its session URL and runs on a pinned pool. These cells silence one
 * such pool (or a class pool, for the S-class baseline) and check how the ack-stall watchdog
 * detects and recovers it:
 *  - MF: a fire on the target connection inside [t_ref + w, t_ref + w + 3 s], honoured (the
 *    connection closes) within 2 s; no fire on other pools.
 *  - MR: the requeued bytes of that connection are > 0 and at most its bytes in flight.
 *  - MP: the target's confirmed bytes advance within t_f + H + 15 s with no other recovery path.
 *  - MQ: after a slot release the next file of the class is admitted within 5 s, with no
 *    handshake to it before; at most one admitted file per class.
 *  - MD: detection within the registered bound; the rate source as registered.
 *  - MO / RO: strict meta-MAC, non-zero unique key and IV, a download, no MAC-gap lines; on a
 *    restart from 0 the key fingerprint is unchanged and no new key is generated.
 *
 * Seam cells silence the pool inside the SDK (URL-scoped send cap, send block or recv swallow);
 * REAL cells silence it in a CONNECT relay (real TLS, real storage server), armed per tunnel
 * from the connection-open observer. A target silenced after credits is armed once its own pool
 * rate is known (ArmAt::PoolRate; else INVALID_STAGING), and a fire whose window came from another
 * rate source than the cell registered is INVALID_STAGING too: after the relaunch the engine has
 * no rate history, and a target silenced at its first credits waits W_MAX for its first fire
 * (SPinWait_Seam covers that cold window). Every cell prints one "[R6775_VERDICT]" line. The
 * expected outcome per arm comes from R6775_ARM (default a2); the criteria never depend on it. An
 * INVALID cell fails with "INVALID_<code>:".
 *
 * Placement: the MR suite runs the seam cells, SPin1g_Real, SPin2_Real, SPinForever_Real_C8, the
 * relay positive controls and, on Windows, the zero-window REAL cells. The other cells need
 * R6775_EXTENDED=1. The ack-stall window is 5 s (hook); R6775_ACKSTALL_S=45 runs the product's
 * 45 s window.
 */

#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/SdkWsUploadTest.h"
#include "wsupload/headers/SilentRelay.h"
#include "wsupload/headers/WsQuotaClientThread.h"
#include "wsupload/headers/WsQuotaHookCaptures.h"
#include "wsupload/headers/WsRestoreCapabilities.h"
#include "wsupload/headers/WsRestoreCellsB.h"
#include "wsupload/headers/WsRestoreHarness.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#ifdef __linux__
#include <sys/types.h>
#include <sys/wait.h>

#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif

class SdkWsUploadPinnedStallTest: public SdkWsUploadTest
{
protected:
    void TearDown() override
    {
#ifndef NDEBUG
        ::mega::globalMegaTestHooks.wsUrlSeamHook.reset();
        ::mega::test::wsupload::restore::clearRestoreHooks();
        if (mRelay)
        {
            // Teardown requests must not go through a relay that may still hold tunnels.
            mRelay->resume();
            if (!megaApi.empty() && megaApi[0])
            {
                ::mega::test::wsupload::restore::cellsb::routeDirect(*megaApi[0]);
            }
        }
#endif
        SdkWsUploadTest::TearDown();
        mRelay.reset();
    }

    ::sdk_test::SilentRelay* relay()
    {
        if (!mRelay)
        {
            mRelay = std::make_unique<::sdk_test::SilentRelay>();
        }
        return mRelay.get();
    }

    std::unique_ptr<::sdk_test::SilentRelay> mRelay;
};

#ifndef NDEBUG

namespace
{

using namespace ::mega::test::wsupload::restore;
using namespace ::mega::test::wsupload::restore::cellsb;

// "Never" verdicts wait >= 3 w + 60 s (07 §6).
long long neverWindowMs()
{
    return 3 * ackStallW0Ms() + 60000;
}

// The silence of one target, evaluated.
struct TargetEval
{
    std::string id;
    unsigned fires = 0;
    bool fired = false;
    FireCheck first;
    OracleResult mr;
    OracleResult mp;
};

std::string evalText(const TargetEval& t)
{
    if (!t.fired)
    {
        return t.id + ":nofire";
    }
    // MF: closed or void; MR is n/a for a void fire (nothing is requeued).
    const bool mf = t.first.windowOk && (t.first.honoured || t.first.voided);
    const std::string mr = t.first.voided ? "n/a(void)" : (t.mr.ok ? "ok" : "FAIL");
    return t.id + ":fires=" + std::to_string(t.fires) + "{" + fireCheckText(t.first) +
           " MF=" + (mf ? "ok" : "FAIL(" + t.first.why + ")") + " MR=" + mr + "(" + t.mr.detail +
           ") MP=" + (t.mp.ok ? "ok" : "FAIL") + "(" + t.mp.detail + ")}";
}

TargetEval evalTarget(StallScenario& sc, const std::string& id, const bool pinnedGate)
{
    TargetEval t;
    t.id = id;
    const RoleFile f = sc.file(id);
    const auto fires = sc.events().firesOf(f.urlh);
    t.fires = static_cast<unsigned>(fires.size());
    if (fires.empty())
    {
        return t;
    }
    t.fired = true;
    t.first =
        checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), pinnedGate);
    t.mr = checkRequeue(t.first, sc.events(), sc.echo());
    // MP runs from the last fire of the first fire's stall: with a per-connection heal, the chunks
    // the first fire requeued may be staged again on a connection still left from it, and are
    // confirmed only after that connection's own fire (rule D).
    const Fire* mpFrom = &fires.front();
    for (std::size_t i = 1; i < fires.size(); ++i)
    {
        const auto fc =
            checkFire(fires[i], sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), pinnedGate);
        if (lineFieldInt(fc.l2, "sameStall").value_or(0) != 1)
        {
            break;
        }
        mpFrom = &fires[i];
    }
    t.mp = checkProgress(fires.front(),
                         *mpFrom,
                         f.tag,
                         f.name,
                         f.url,
                         sc.e1(),
                         sc.events(),
                         sc.recorder(),
                         f.urlh,
                         f.fileno);
    return t;
}

bool targetGreen(const TargetEval& t)
{
    // MF: closed <= 2 s after the fire, or void (no close; MR then n/a).
    return t.fired && t.first.windowOk && (t.first.honoured || t.first.voided) &&
           (t.first.voided || t.mr.ok) && t.mp.ok;
}

// The start of a target's silence for the "never" window: its first open after the release
// (a waiting file starts late), else its arm, else the release.
Clock::time_point silenceStart(StallScenario& sc, const std::string& id)
{
    Clock::time_point t = sc.releasedAt();
    if (const auto a = sc.armedAt(id); a && *a > t)
    {
        t = *a;
    }
    if (const auto o = sc.firstOpen(id); o && *o > t)
    {
        t = *o;
    }
    return t;
}

// The window the build publishes for the pinned pool of `urlh` in the latest E1 sample
// (pinnedWindowMs); empty where it publishes none.
std::optional<long long> publishedWindowMs(StallScenario& sc, const std::string& urlh)
{
    const auto last = sc.e1().last();
    return last ? pinnedWindowMs(last->s, urlh) : std::nullopt;
}

std::string publishedWindowText(StallScenario& sc, const std::string& urlh)
{
    const auto last = sc.e1().last();
    const auto* p = last ? poolOfUrlh(last->s, urlh, true) : nullptr;
    const auto w = publishedWindowMs(sc, urlh);
    return "{w=" + (w ? std::to_string(*w) : std::string("-")) +
           "ms rateSrc=" + (p && !p->rateSrc.empty() ? p->rateSrc : std::string("-")) +
           " rpBps=" + (p ? std::to_string(std::llround(p->rpBps)) : std::string("-")) + "}";
}

// The never window of a target (L2): neverWindowMs(), and at least the window the build publishes
// for its pool + 3 s + 60 s, so a fire due as late as w + 3 s is still seen whatever the window
// (2 Bout / Rp, hist or floor), never a wait derived from W0 alone.
long long neverWindowOf(StallScenario& sc, const std::string& id)
{
    long long neverMs = neverWindowMs();
    if (const auto w = publishedWindowMs(sc, sc.file(id).urlh))
    {
        neverMs = std::max(neverMs, *w + 3000 + 60000);
    }
    return neverMs;
}

// The window a target's episodes run on: the one the build publishes, else `fallbackMs`.
long long episodeWindowOf(StallScenario& sc, const std::string& id, const long long fallbackMs)
{
    return publishedWindowMs(sc, sc.file(id).urlh).value_or(fallbackMs);
}

// The window a target's episodes run on, for a wait's cap: the largest window the build published
// for the target's pool since the target was armed (before the arm a restored pool publishes the
// cold floor / engine-0 window, which no episode runs on). A later smaller window (a reconnect)
// or a sample without one must not shorten a wait that earlier episodes need; `fallbackMs` only
// applies until the first published window. One instance per wait (captured by reference in its
// cap).
struct MaxPublishedWindow
{
    std::optional<long long> maxMs;

    long long operator()(StallScenario& sc, const std::string& id, const long long fallbackMs)
    {
        const auto armed = sc.armedAt(id);
        const auto last = sc.e1().last();
        if (armed && last && last->t >= *armed)
        {
            if (const auto w = pinnedWindowMs(last->s, sc.file(id).urlh))
            {
                maxMs = maxMs && *maxMs > *w ? maxMs : w;
            }
        }
        return maxMs.value_or(fallbackMs);
    }
};

// A cap that never cuts a target's never window short: capMs, or the time from `t0` to its
// silence start plus its never window (re-evaluated as the build publishes its window).
std::function<long long()> neverCap(StallScenario& sc,
                                    const std::vector<std::string>& ids,
                                    const Clock::time_point t0,
                                    const long long capMs)
{
    return [&sc, ids, t0, capMs]()
    {
        long long cap = capMs;
        for (const auto& id: ids)
        {
            if (sc.firstOpen(id))
            {
                cap = std::max(cap,
                               msBetween(t0, silenceStart(sc, id)) + neverWindowOf(sc, id) + 1000);
            }
        }
        return cap;
    };
}

// The rate source the build publishes for `id`'s pinned pool when it is outside the registered
// set and steady: the same value in the latest E1 sample and in the one 5 s earlier, both from 3 s
// after the target's silence was armed and its first open (a gated target shows its pool rate
// only once the gate is met). The cell then runs a regime it did not register (e.g. the cold
// floor window, W_MAX, in an MR cell staged warm): INVALID_STAGING, judged without waiting for the
// fire.
std::optional<std::string> unregisteredPublishedRateSrc(StallScenario& sc, const std::string& id)
{
    const auto registered = sc.registeredRateSrc(id);
    const auto open = sc.firstOpen(id);
    const auto armed = sc.armedAt(id);
    if (registered.empty() || !open || !armed)
    {
        return std::nullopt;
    }
    const auto from = std::max(*open, *armed) + Ms(3000);
    const auto now = Clock::now();
    const auto earlier = sc.e1().lastBefore(now - Ms(5000));
    if (!earlier || earlier->t < from)
    {
        return std::nullopt;
    }
    const std::string urlh = sc.file(id).urlh;
    const auto srcOf = [&urlh](const std::optional<E1Sample>& smp)
    {
        const auto* p = smp ? poolOfUrlh(smp->s, urlh, true) : nullptr;
        return p ? p->rateSrc : std::string{};
    };
    const std::string src = srcOf(sc.e1().last());
    if (src.empty() || registered.count(src) || srcOf(earlier) != src)
    {
        return std::nullopt;
    }
    // Until the relaunched engine's first credit a floor window is the only one the product can
    // publish; it is a wrong regime only if nothing credits within the pool-rate gate's time, or if
    // it is still steady from 3 s after that credit (the product republishes at its next manager
    // pass, the cell sees it in the next E1 sample: the same allowance the rule gives the open).
    if (src == "floor")
    {
        const auto fc = sc.events().firstCreditSince(sc.releasedAt());
        if (fc ? earlier->t < *fc + Ms(3000) : msSince(sc.releasedAt()) < kPoolRateGateTimeoutMs)
        {
            return std::nullopt;
        }
    }
    return src;
}

// The silence start of a target (silenceStart) as the anchor of a quiet wait (waitQuietShifted).
AnchorFn silenceAnchor(StallScenario& sc)
{
    return [&sc](const std::string& id)
    {
        return silenceStart(sc, id);
    };
}

// Waits until every target fired once, was quiet for its never window (neverWindowOf, from its
// silence start or its last server frame or accepted write after it, quietSince; re-evaluated at
// each poll), its pool-rate gate failed or it runs an unregistered window regime
// (unregisteredPublishedRateSrc). capMs never cuts a never window short (neverCap).
void waitFiresOrNever(StallScenario& sc, const std::vector<std::string>& ids, const long long capMs)
{
    (void)waitQuietShifted(
        sc,
        ids,
        silenceAnchor(sc),
        [&]()
        {
            bool all = true;
            for (const auto& id: ids)
            {
                const bool fired = !sc.firesOn(id).empty();
                const bool expired = sc.firstOpen(id) &&
                                     quietFor(sc, id, silenceStart(sc, id), neverWindowOf(sc, id));
                all = all && (fired || expired || sc.gateFailed(id) ||
                              unregisteredPublishedRateSrc(sc, id));
            }
            return all;
        },
        neverCap(sc, ids, Clock::now(), capMs));
}

// Waits until every role finished (or `ms` elapsed).
// Waits until every role but `except` finished (or was cancelled). The budget is in events, not in
// wall time (L6): it ends once none of the files waited for advanced its confirmed bytes (E1) for
// idleMs, so a loaded uplink that is slow but moving never runs it out, while a helper that keeps
// moving (in `except`) does not hide a stuck file; kFinishHardCapMs bounds the whole wait.
constexpr long long kFinishHardCapMs = 30 * 60 * 1000;

bool waitAllFinished(StallScenario& sc,
                     const long long idleMs,
                     const std::set<std::string>& except = {})
{
    // The tags of the files waited for; a role whose tag is not known yet (a fresh file nobody
    // armed) makes every file count.
    std::set<int> watched;
    bool watchAll = false;
    const auto allDone = [&sc, &except, &watched, &watchAll]()
    {
        watched.clear();
        watchAll = false;
        bool done = true;
        for (const auto& f: sc.files())
        {
            if (!except.count(f.role.id) && !sc.finished(f.role.id) && !sc.cancelled(f.role.id))
            {
                done = false;
                watchAll = watchAll || f.tag == 0;
                watched.insert(f.tag);
            }
        }
        return done;
    };
    const auto t0 = Clock::now();
    auto lastProgress = t0;
    std::map<std::uint32_t, m_off_t> confirmed;
    while (!allDone())
    {
        if (const auto last = sc.e1().last())
        {
            for (const auto& f: last->s.files)
            {
                if (!watchAll && !watched.count(f.tag))
                {
                    continue;
                }
                auto& seen = confirmed[f.fileno];
                if (f.confirmed > seen)
                {
                    seen = f.confirmed;
                    lastProgress = Clock::now();
                }
            }
        }
        if (msSince(lastProgress) > idleMs || msSince(t0) > kFinishHardCapMs)
        {
            return allDone();
        }
        std::this_thread::sleep_for(Ms(200));
    }
    return true;
}

// The fresh roles that are not targets: helpers that keep credits flowing at a fire (siblings,
// engine warmers). Their completion is no part of a verdict.
std::set<std::string> helperIds(StallScenario& sc, const std::vector<std::string>& targets)
{
    std::set<std::string> out;
    for (const auto& f: sc.files())
    {
        if (!f.role.restored &&
            std::find(targets.begin(), targets.end(), f.role.id) == targets.end())
        {
            out.insert(f.role.id);
        }
    }
    return out;
}

// Cancels the unfinished helpers once the verdict no longer needs them: "helpersCancelled=F1,F2".
std::string cancelHelpers(StallScenario& sc, const std::set<std::string>& helpers)
{
    std::string ids;
    for (const auto& id: sc.cancelUnfinished({helpers.begin(), helpers.end()}))
    {
        ids += (ids.empty() ? "" : ",") + id;
    }
    return "helpersCancelled=" + (ids.empty() ? std::string("-") : ids);
}

std::vector<std::string> allIds(StallScenario& sc)
{
    std::vector<std::string> out;
    for (const auto& f: sc.files())
    {
        out.push_back(f.role.id);
    }
    return out;
}

// In a cell function returning bool: an invalid silencer fails the cell with
// "INVALID_<code>:" (never a skip) and returns false.
#define CELLSB_REQUIRE_VALID(SC, ID) \
    do \
    { \
        if (const auto inv = (SC).validity(ID)) \
        { \
            (SC).cleanup(); \
            ADD_FAILURE() << invalidMessage(inv->first, inv->second); \
            return false; \
        } \
    } \
    while (0)

// E1 of the last sample: the admission commit's variant (INVALID_NO_ADMISSION on a1/a2).
#define CELLSB_REQUIRE_ADMISSION_VARIANT(SC) \
    do \
    { \
        if (const auto last = (SC).e1().last()) \
        { \
            if (const auto why = noAdmissionReason(last->s)) \
            { \
                (SC).cleanup(); \
                ADD_FAILURE() << invalidMessage(InvalidCode::NoAdmission, *why); \
                return false; \
            } \
        } \
    } \
    while (0)

// Admission time of a role's URL (E1: its pinned pool first admitted).
std::optional<Clock::time_point> admittedAt(StallScenario& sc, const std::string& id)
{
    return admitLineAt(sc.echo(), sc.file(id).urlh, sc.releasedAt());
}

// The standard silent-target cell: wait for a fire on each target (never window), evaluate
// MF/MR/MP per target, then wait for every role to finish and run MO. RED signature: no target
// fired within its never window. Extra criteria (MQ, MD, sibling flow) come from `extra`, which
// returns false with a reason to fail GREEN.
struct StdOpts
{
    std::vector<std::string> targets;
    bool pinnedGate = true;
    long long capMs = 170000;
    long long finishMs = 120000;
    std::function<bool(StallScenario&, std::string&)> extra;
    // Evaluated once the files finished (or stopped): a reason makes the run INVALID_STAGING.
    std::function<std::optional<std::string>(StallScenario&)> invalidIf;
    // Evaluated next: true = the registered RED signature held (reported as Red with `why`).
    std::function<bool(StallScenario&, std::string&)> registeredRed;
};

bool runStandardCell(StallScenario& sc, const StdOpts& o)
{
    waitFiresOrNever(sc, o.targets, o.capMs);
    for (const auto& id: o.targets)
    {
        CELLSB_REQUIRE_VALID(sc, id);
        if (const auto src = unregisteredPublishedRateSrc(sc, id); src && sc.firesOn(id).empty())
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                            id + " runs rateSrc=" + *src + " (unregistered)" +
                                                publishedWindowText(sc, sc.file(id).urlh));
            return false;
        }
    }
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    bool anyFired = false;
    for (const auto& id: o.targets)
    {
        anyFired = anyFired || !sc.firesOn(id).empty();
    }
    if (!anyFired)
    {
        std::string detail;
        for (const auto& id: o.targets)
        {
            detail += (detail.empty() ? "" : " ") + id + ":nofire" +
                      publishedWindowText(sc, sc.file(id).urlh) + " " +
                      serverFramesText(sc, id, silenceStart(sc, id));
        }
        return sc.report(Outcome::Red, "signature=NO_FIRE_ON_TARGET " + detail);
    }
    // MP is judged from the E1 history once the files finished (or stopped progressing). The
    // fresh helpers are not waited for: they are cancelled once the rest finished.
    const auto helpers = helperIds(sc, o.targets);
    bool allGreen = waitAllFinished(sc, o.finishMs, helpers);
    std::string detail = allGreen ? "" : "notAllFinished ";
    detail += cancelHelpers(sc, helpers);
    if (o.invalidIf)
    {
        if (const auto why = o.invalidIf(sc))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging, *why + " " + detail);
            return false;
        }
    }
    if (o.registeredRed)
    {
        std::string why;
        if (o.registeredRed(sc, why))
        {
            return sc.report(Outcome::Red, why + " " + detail);
        }
    }
    std::vector<TargetEval> evals;
    for (const auto& id: o.targets)
    {
        evals.push_back(evalTarget(sc, id, o.pinnedGate));
        allGreen = allGreen && targetGreen(evals.back());
    }
    for (const auto& e: evals)
    {
        detail += (detail.empty() ? "" : " ") + evalText(e);
    }
    for (const auto& id: o.targets)
    {
        detail += " " + serverFramesText(sc, id, silenceStart(sc, id));
    }
    const auto others = sc.firesOutside(o.targets);
    if (!others.empty())
    {
        allGreen = false;
        detail += " firesOnNonTargets=" + std::to_string(others.size());
    }
    if (o.extra)
    {
        std::string why;
        if (!o.extra(sc, why))
        {
            allGreen = false;
        }
        detail += " " + why;
    }
    const auto mo = sc.verify({}, /*requireAll=*/allGreen);
    detail += " MO=" + mo.str();
    allGreen = allGreen && mo.ok;
    return sc.report(allGreen ? Outcome::Green : Outcome::RedOther, detail);
}

// The heads oracle's options of a cell (checkHeads; the rest of HeadsSpec comes from the
// scenario).
struct SlotPassOpts
{
    // Release reasons after which a pinned pool may stay a held head: {"turn"} in the
    // zero-window, pile-up and stuck-reader cells, none elsewhere.
    std::set<std::string> heldReasons;
    std::vector<std::string> stuck; // roles blocked inside a send (C7, C8)
    long long stuckWindowMs = 0;
    int expectedStuckYields = -1;
};

HeadsSpec headsSpecOf(StallScenario& sc, const SlotPassOpts& o)
{
    HeadsSpec h;
    h.conns = static_cast<unsigned>(sc.spec().conns);
    h.heldReasons = o.heldReasons;
    for (const auto& f: sc.files())
    {
        (f.role.restored ? h.restoredClasses : h.freshClasses).insert(f.cls);
    }
    for (const auto& id: o.stuck)
    {
        h.stuckUrlhs.insert(sc.file(id).urlh);
    }
    h.stuckWindowMs = o.stuckWindowMs;
    h.expectedStuckYields = o.expectedStuckYields;
    return h;
}

// MQ criterion for `extra`: each (released, next) pair passes the slot, and the heads per class
// hold for the whole cell (checkHeads, C1-C8).
std::function<bool(StallScenario&, std::string&)>
    slotPasses(const std::vector<std::pair<std::string, std::string>>& pairs,
               const SlotPassOpts& opts = {})
{
    return [pairs, opts](StallScenario& sc, std::string& why)
    {
        bool ok = true;
        for (const auto& [rel, next]: pairs)
        {
            const RoleFile r = sc.file(rel);
            const RoleFile n = sc.file(next);
            const auto mq =
                checkSlotPass(r.urlh, n.urlh, n.url, sc.events(), sc.echo(), sc.releasedAt());
            ok = ok && mq.ok;
            why +=
                "MQ(" + rel + "->" + next + ")=" + (mq.ok ? "ok" : "FAIL") + "(" + mq.detail + ") ";
        }
        const auto heads = checkHeads(headsSpecOf(sc, opts), sc.e1(), sc.echo(), sc.releasedAt());
        ok = ok && heads.ok;
        why += std::string("heads=") + (heads.ok ? "ok" : "FAIL") + "(" + heads.detail + ") ";
        return ok;
    };
}

std::function<bool(StallScenario&, std::string&)>
    allOf(std::vector<std::function<bool(StallScenario&, std::string&)>> fns)
{
    return [fns](StallScenario& sc, std::string& why)
    {
        bool ok = true;
        for (const auto& f: fns)
        {
            ok = f(sc, why) && ok;
        }
        return ok;
    };
}

// MD criterion for `extra`.
std::function<bool(StallScenario&, std::string&)> detection(const std::string& id,
                                                            const std::set<std::string>& rateSrc,
                                                            const bool pinnedGate = true)
{
    return [id, rateSrc, pinnedGate](StallScenario& sc, std::string& why)
    {
        const auto fires = sc.firesOn(id);
        if (fires.empty())
        {
            why += "MD(" + id + ")=FAIL(no fire) ";
            return false;
        }
        const auto fc =
            checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), pinnedGate);
        const auto md = checkDetection(fc, silenceStart(sc, id), rateSrc);
        why += "MD(" + id + ")=" + (md.ok ? "ok" : "FAIL") + "(" + md.detail + ") ";
        return md.ok;
    };
}

// r67d (rule D): the connections a partial first fire left behind on a role's pool. A leftover is
// an OPEN connection with bytes in flight in the last E1 sample before the first fire that was
// not fired on in the first fire's pass. Each one must be fired on within the first fire's window
// + kLeftoverSlackMs of the later of the pool's newest inbound frame (E1: the newest lastInbound
// over its OPEN connections) and its own last send-accept (the registered bound R8), or be heard
// from (a frame after the first fire); its L2 says sameStall=1 (when the build logs the key), uses
// a window <= 1.2 x the first and stays in episode 1.
struct LeftoverCheck
{
    bool fired = false; // the role's pool was fired on
    unsigned leftover = 0;
    unsigned notFired = 0; // leftovers neither fired on nor heard from
    unsigned late = 0; // leftovers fired on after the bound
    unsigned badLines = 0; // leftover L2 lines that break rule D
    unsigned waves = 0; // passes with fires on the pool (a gap > 1 s starts a new one)
    std::string detail;
};

constexpr long long kLeftoverSlackMs = 5000;
constexpr long long kSamePassMs = 300;

LeftoverCheck checkLeftovers(StallScenario& sc, const std::string& id)
{
    LeftoverCheck c;
    const RoleFile f = sc.file(id);
    const auto fires = sc.firesOn(id);
    if (fires.empty())
    {
        c.detail = "leftover(" + id + ")=nofire";
        return c;
    }
    c.fired = true;
    const Fire& first = fires.front();
    const auto firstFc =
        checkFire(first, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), /*pinnedGate=*/true);
    const bool logsSameStall = lineFieldInt(firstFc.l2, "sameStall").has_value();
    c.waves = 1;
    Clock::time_point prev = first.t;
    std::set<std::uint16_t> firstPass;
    for (const auto& x: fires)
    {
        c.waves += msBetween(prev, x.t) > 1000 ? 1u : 0u;
        prev = x.t;
        if (msBetween(first.t, x.t) <= kSamePassMs)
        {
            firstPass.insert(x.port);
        }
    }
    std::set<std::uint16_t> left;
    if (const auto before = sc.e1().lastBefore(first.t))
    {
        if (const auto* p = poolOfUrlh(before->s, f.urlh, true))
        {
            for (const auto& cn: p->conns)
            {
                if (cn.readyState == 1 && cn.inFlightChunks > 0 && cn.localPort &&
                    !firstPass.count(cn.localPort))
                {
                    left.insert(cn.localPort);
                }
            }
        }
    }
    c.leftover = static_cast<unsigned>(left.size());
    const auto samples = sc.e1().samples();
    const auto poolFrameAt = [&samples, &f](const Clock::time_point t)
    {
        std::optional<Clock::time_point> newest;
        for (const auto& smp: samples)
        {
            const auto* p = smp.t <= t ? poolOfUrlh(smp.s, f.urlh, true) : nullptr;
            for (const auto& cn: p ? p->conns : std::vector<Snapshot::Conn>{})
            {
                if (cn.readyState == 1 && cn.lastInboundAgeDs >= 0)
                {
                    const auto at = smp.t - Ms(static_cast<long long>(cn.lastInboundAgeDs) * 100);
                    newest = newest ? std::max(*newest, at) : at;
                }
            }
        }
        return newest;
    };
    const auto heardAfter = [&samples, &f](const std::uint16_t port, const Clock::time_point t)
    {
        for (const auto& smp: samples)
        {
            const auto* p = smp.t > t ? poolOfUrlh(smp.s, f.urlh, true) : nullptr;
            for (const auto& cn: p ? p->conns : std::vector<Snapshot::Conn>{})
            {
                if (cn.localPort == port && cn.readyState == 1 && cn.lastInboundAgeDs >= 0 &&
                    smp.t - Ms(static_cast<long long>(cn.lastInboundAgeDs) * 100) > t)
                {
                    return true;
                }
            }
        }
        return false;
    };
    std::ostringstream os;
    os << "leftover(" << id << "): firstW=" << firstFc.wMs
       << "ms firstSrc=" << (firstFc.rateSrc.empty() ? "-" : firstFc.rateSrc)
       << " firstPass=" << firstPass.size() << " left=" << left.size() << " waves=" << c.waves;
    for (const auto port: left)
    {
        const Fire* lf = nullptr;
        for (const auto& x: fires)
        {
            if (x.port == port && msBetween(first.t, x.t) > kSamePassMs)
            {
                lf = &x;
                break;
            }
        }
        if (!lf)
        {
            const bool heard = heardAfter(port, first.t);
            c.notFired += heard ? 0u : 1u;
            os << " " << port << (heard ? ":heard" : ":NOT_FIRED");
            continue;
        }
        auto frame = poolFrameAt(lf->t);
        if (const auto smp = sc.e1().lastBefore(lf->t))
        {
            const auto* p = poolOfUrlh(smp->s, f.urlh, true);
            for (const auto& cn: p ? p->conns : std::vector<Snapshot::Conn>{})
            {
                if (cn.localPort == port && cn.lastSendAgeDs >= 0)
                {
                    const auto accept = smp->t - Ms(static_cast<long long>(cn.lastSendAgeDs) * 100);
                    frame = frame ? std::max(*frame, accept) : accept;
                }
            }
        }
        const long long afterFrameMs = frame ? msBetween(*frame, lf->t) : -1;
        const bool inTime = afterFrameMs >= 0 && afterFrameMs <= firstFc.wMs + kLeftoverSlackMs;
        c.late += inTime ? 0u : 1u;
        const auto fc =
            checkFire(*lf, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), /*pinnedGate=*/true);
        const auto same = lineFieldInt(fc.l2, "sameStall");
        const auto ep = lineFieldInt(fc.l2, "episode");
        const bool lineOk =
            (!logsSameStall || same.value_or(0) == 1) &&
            static_cast<double>(fc.wMs) <= 1.2 * static_cast<double>(firstFc.wMs) + 100 &&
            ep.value_or(1) <= 1;
        c.badLines += lineOk ? 0u : 1u;
        os << " " << port << ":fired+" << msBetween(first.t, lf->t)
           << "ms afterRef=" << afterFrameMs << "ms w=" << fc.wMs
           << "ms src=" << (fc.rateSrc.empty() ? "-" : fc.rateSrc)
           << " sameStall=" << (same ? std::to_string(*same) : "-")
           << " episode=" << (ep ? std::to_string(*ep) : "-") << (inTime ? "" : " LATE")
           << (lineOk ? "" : " BADLINE");
    }
    c.detail = os.str();
    return c;
}

// Adds the leftover oracle to a cell's options: LEFTOVER_NOT_FIRED is a registered RED; a bad
// leftover L2 fails the cell. requirePartial: a first fire that took every connection with bytes
// in flight is INVALID_STAGING (the cell did not build its shape), and so is a run with fewer than
// minWaves waves whose leftovers were all fired on in time.
void addLeftoverOracle(StdOpts& o,
                       const std::string& id,
                       const bool requirePartial,
                       const unsigned minWaves = 0)
{
    if (requirePartial)
    {
        o.invalidIf = [id, minWaves](StallScenario& sc) -> std::optional<std::string>
        {
            const auto c = checkLeftovers(sc, id);
            if (c.fired && c.leftover == 0)
            {
                return "first fire not partial: " + c.detail;
            }
            if (c.fired && c.notFired + c.late == 0 && c.waves < minWaves)
            {
                return "fewer than " + std::to_string(minWaves) + " waves: " + c.detail;
            }
            return std::nullopt;
        };
    }
    o.registeredRed = [id](StallScenario& sc, std::string& why)
    {
        const auto c = checkLeftovers(sc, id);
        if (c.notFired + c.late == 0)
        {
            return false;
        }
        why = "signature=LEFTOVER_NOT_FIRED " + c.detail;
        return true;
    };
    o.extra = allOf({o.extra ? o.extra :
                               [](StallScenario&, std::string&)
                         {
                             return true;
                         },
                     [id](StallScenario& sc, std::string& why)
                     {
                         const auto c = checkLeftovers(sc, id);
                         why += c.detail + " ";
                         return c.badLines == 0;
                     }});
}

// "0 handshakes to a waiting URL": handshakes to the role's URL before its admission.
std::function<bool(StallScenario&, std::string&)> noHandshakeWhileWaiting(const std::string& id)
{
    return [id](StallScenario& sc, std::string& why)
    {
        const RoleFile f = sc.file(id);
        const auto adm = admittedAt(sc, id);
        const unsigned early =
            adm ? sc.events().handshakesTo(f.url, sc.releasedAt(), *adm - Ms(250)) : 0u;
        const bool ok = adm && early == 0;
        why +=
            "waitingHandshakes(" + id + ")=" + (adm ? std::to_string(early) : "notAdmitted") + " ";
        return ok;
    };
}

// Siblings' acks flow at the target's fire: some other pool had an inbound frame within W0
// before the fire (the engine gate would have stayed closed).
std::function<bool(StallScenario&, std::string&)> siblingsFlowAtFire(const std::string& id)
{
    return [id](StallScenario& sc, std::string& why)
    {
        const auto fires = sc.firesOn(id);
        if (fires.empty())
        {
            why += "siblingsFlow=nofire ";
            return false;
        }
        const auto smp = sc.e1().lastBefore(fires.front().t);
        long long newestOtherMs = -1;
        if (smp)
        {
            const std::string urlh = sc.file(id).urlh;
            for (const auto& p: smp->s.pools)
            {
                if (p.urlh == urlh)
                {
                    continue;
                }
                for (const auto& c: p.conns)
                {
                    if (c.readyState == 1 && c.lastInboundAgeDs >= 0)
                    {
                        const long long age = static_cast<long long>(c.lastInboundAgeDs) * 100 +
                                              msBetween(smp->t, fires.front().t);
                        if (newestOtherMs < 0 || age < newestOtherMs)
                        {
                            newestOtherMs = age;
                        }
                    }
                }
            }
        }
        const bool ok = newestOtherMs >= 0 && newestOtherMs < ackStallW0Ms();
        why += "siblingInboundAgeAtFireMs=" + std::to_string(newestOtherMs) + " ";
        return ok;
    };
}

Role restoredRole(const std::string& id,
                  const SizeRole r,
                  const std::size_t want,
                  const int group = -1)
{
    Role x;
    x.id = id;
    x.sizeRole = r;
    x.want = want;
    x.restored = true;
    x.group = group;
    return x;
}

Role freshRole(const std::string& id, const SizeRole r, const std::size_t want)
{
    Role x;
    x.id = id;
    x.sizeRole = r;
    x.want = want;
    x.restored = false;
    return x;
}

SilenceSpec capSilence(const std::string& id,
                       const std::uint64_t bytesPerConn,
                       const bool healOnFire = true,
                       const ArmAt at = ArmAt::BeforeRelease)
{
    SilenceSpec s;
    s.target = id;
    s.kind = Silence::SendCap;
    s.param = bytesPerConn;
    s.healOnFire = healOnFire;
    s.at = at;
    return s;
}

SilenceSpec blockSilence(const std::string& id, const std::uint64_t ms, const ArmAt at)
{
    SilenceSpec s;
    s.target = id;
    s.kind = Silence::SendBlock;
    s.param = ms;
    s.healOnFire = false;
    s.at = at;
    return s;
}

SilenceSpec relaySilence(const std::string& id,
                         const ::sdk_test::RelayArm arm,
                         const bool healOnFire = true,
                         const ArmAt at = ArmAt::FirstCredit)
{
    SilenceSpec s;
    s.target = id;
    s.kind = Silence::Relay;
    s.relay = arm;
    s.healOnFire = healOnFire;
    s.at = at;
    return s;
}

// Fresh sibling size: large enough to keep acks flowing through a target's stall.
std::size_t siblingBytes()
{
    return static_cast<std::size_t>(envInt("R6775_SIBLING_MIB", 256)) * kMiB;
}

constexpr std::uint64_t kCap4M = 4 * kMiB;
// Below the first chunk. The cap counts from each connection's baseline, so the first curlSend of a
// connection still passes: on Linux and macOS it takes less than a chunk and the target gets no
// credit; on Windows whole small frames can leave in it and credit (Jenkins #10906). Only param = 0
// refuses the first call too.
constexpr std::uint64_t kCapNoCredit = 64 * kKiB;

// A silence armed once the target's own pool rate is known (ArmAt::PoolRate): its window then
// describes the link, and its fires are registered at rateSrc=pool (any other source:
// INVALID_STAGING). Armed at its first credits instead, a restored target gets a cold window
// (W_MAX after the relaunch) and no fire within the cell.
SilenceSpec poolRateGated(SilenceSpec s)
{
    s.at = ArmAt::PoolRate;
    s.rateSrc = {"pool"};
    return s;
}

// The forever cells' staging gate (SilenceSpec::allConnsOpen): armed once all C connections of
// the target are open; the hold then fills them, so each can stall and fire in episode 1.
SilenceSpec allConnsOpen(SilenceSpec s)
{
    s.allConnsOpen = true;
    return s;
}

// The app cap of the pool-rate gate (ScenarioSpec::gateCapBps): its 2.5 s of credits confirm a
// few MB, so the target keeps the bytes its silence needs (uncapped, a 48 MiB target confirms
// most of its file in that time).
constexpr long long kGateCapBps = 2000000;

// The gate cap of the forever relay cells (A-r67c): 16 MiB/s while the pool-rate gate counts its
// 2.5-3 s of credits, about 48 MiB of the 256 MiB target, so >= 200 MiB are left at the gate; the
// cap stays until the arm (allConnsOpen), which needs C x 16 MiB of them; the gate's rate keeps
// the window typically <= 12 s (w = 2 Bout / Rp, 2 x 96 MiB / 16 MiB/s); a slow first 3 s gives a
// longer window (about 64 s seen), which the waits follow.
constexpr long long kForeverGateCapBps = 16 * 1024 * 1024;

// The app cap of a warm-staged cell whose healthy file must credit for a fixed time (L4): 2 MiB/s,
// so a 32 MiB file with any PRE below 27 MiB credits for more than 2.5 s whatever the link.
constexpr long long kWarmCapBps = 2 * 1024 * 1024;

// ---------------------------------------------------------------------------------------------
// Pinned-forever: exactly 3 episodes, one invalidation, restart on a fresh URL, RO.
// ---------------------------------------------------------------------------------------------

// coldWindow: A's window is the cold one (W_MAX; no rate of its own, of the engine or of its
// history) until the build publishes one. The episodes and the never window follow the window the
// build publishes (L2).
bool runForeverCell(StallScenario& sc, const int conns, const bool coldWindow = false)
{
    const RoleFile a = sc.file("A");
    // 3 (w + H) + 60 s, H bounded by 10 s here.
    const long long w0 = coldWindow ? kColdWindowMs : ackStallW0Ms();
    MaxPublishedWindow capWindow;
    const auto capMs = [&sc, w0, &capWindow]()
    {
        return 3 * (capWindow(sc, "A", w0) + 10000) + 60000 + 60000;
    };
    (void)waitQuietShifted(
        sc,
        {"A"},
        silenceAnchor(sc),
        [&]()
        {
            if (!sc.events().invalidationsOf(a.urlh).empty() || sc.gateFailed("A"))
            {
                return true;
            }
            const bool noFire = sc.firesOn("A").empty();
            return noFire && sc.firstOpen("A") &&
                   quietFor(sc, "A", silenceStart(sc, "A"), neverWindowOf(sc, "A"));
        },
        capMs);
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    const auto fires = sc.firesOn("A");
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const std::string frames = serverFramesText(sc, "A", silenceStart(sc, "A"));
    if (fires.empty())
    {
        return sc.report(Outcome::Red,
                         "signature=NO_FIRE_ON_TARGET invalidations=" + std::to_string(inv.size()) +
                             " " + frames);
    }
    std::string detail = frames + " ";
    bool green = true;
    // Episode 1 (L8): every connection of A that was open at its first fire and had bytes in flight
    // between A's arm and that fire fires before the L3, whenever its own silence began: a relay
    // that absorbs per tunnel lets some go silent seconds later, so their first fire can land in
    // another episode's time. Not "C fires before the first reconnect + W0".
    const auto firstFireAt = fires.front().t;
    const auto l3At = inv.empty() ? Clock::now() : inv.front().t;
    // Staging validity: a connection with nothing in flight cannot stall, so the silence counts
    // only once C connections of A had bytes in flight (E1, between its arm and its first fire);
    // else INVALID_STAGING (the relay cells arm once all C connections are open: allConnsOpen).
    const auto armAt = sc.armedAt("A").value_or(sc.releasedAt());
    std::set<std::uint16_t> inFlightPorts;
    for (const auto& smp: sc.e1().samples())
    {
        const auto* p = poolOfUrlh(smp.s, a.urlh, true);
        if (!p || smp.t < armAt || smp.t > firstFireAt)
        {
            continue;
        }
        for (const auto& c: p->conns)
        {
            if (c.readyState == 1 && c.inFlightBytes > 0 && c.localPort)
            {
                inFlightPorts.insert(c.localPort);
            }
        }
    }
    std::set<const void*> episode1Conns;
    unsigned episode1Open = 0;
    for (const auto& o: sc.events().opensOf(a.urlh, sc.releasedAt(), firstFireAt))
    {
        const auto c = sc.events().closeOf(o.conn, o.t);
        if (!c || c->t >= firstFireAt)
        {
            ++episode1Open;
            if (inFlightPorts.count(o.port))
            {
                episode1Conns.insert(o.conn);
            }
        }
    }
    if (episode1Conns.size() < static_cast<std::size_t>(conns))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        std::to_string(episode1Conns.size()) + "/" +
                                            std::to_string(conns) +
                                            " connections of A had bytes in flight between its "
                                            "arm and its first fire (" +
                                            std::to_string(episode1Open) + " open): " + frames);
        return false;
    }
    std::set<const void*> episode1Fired;
    for (const auto& f: fires)
    {
        if (f.t <= l3At && episode1Conns.count(f.conn))
        {
            episode1Fired.insert(f.conn);
        }
    }
    const auto episode1Fires = static_cast<unsigned>(episode1Fired.size());
    // Episode count from the L2 fields (c1+) and the single L3.
    long long maxEpisode = 0;
    for (const auto& l: sc.echo().lines(kL2Marker, sc.releasedAt()))
    {
        if (lineField(l.text, "urlh") == a.urlh)
        {
            maxEpisode =
                std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
        }
    }
    const auto l3 = sc.lines(kL3Marker, "urlh=" + a.urlh);
    const long long timeToL3Ms = inv.empty() ? -1 : msBetween(fires.front().t, inv.front().t);
    green = green && episode1Fires >= static_cast<unsigned>(conns) &&
            episode1Fires == episode1Conns.size() && maxEpisode == 3 && l3 == 1 && inv.size() == 1;
    detail += "fires=" + std::to_string(fires.size()) +
              " episode1ConnsFired=" + std::to_string(episode1Fires) + "/" +
              std::to_string(episode1Conns.size()) +
              " episode1Open=" + std::to_string(episode1Open) +
              " maxEpisode=" + std::to_string(maxEpisode) + " L3=" + std::to_string(l3) +
              " invalidations=" + std::to_string(inv.size()) +
              " timeToL3Ms=" + std::to_string(timeToL3Ms) + " capWindowMaxMs=" +
              (capWindow.maxMs ? std::to_string(*capWindow.maxMs) : std::string("-"));
    // Restart on a fresh URL and completion (an idle budget: a slow agent that keeps moving does
    // not run it out).
    const bool done = waitAllFinished(sc, 180000);
    const auto afterAt = sc.recordRestart("A");
    green = green && done && sc.completed("A") && afterAt.has_value();
    detail += std::string(" restartOnOtherUrl=") + (afterAt ? "yes" : "no");
    std::string why;
    green = slotPasses({{"A", "B"}})(sc, why) && green;
    detail += " " + why;
    std::map<std::string, Clock::time_point> restartAt;
    if (!inv.empty())
    {
        restartAt["A"] = inv.front().t;
    }
    const auto mo = sc.verify({"A"}, /*requireAll=*/green, restartAt);
    detail += " MO+RO=" + mo.str();
    green = green && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// SDup: the healed ack loss leaves the server holding bytes whose acks never came, so
// its completion token arrives with chunk MACs unconfirmed and the SDK-6795 gate refuses it once
// (event 800042) before the upload completes resumed, as in the merged
// SdkUploadIntegrityTest.ResumeWithPendingAcks. The oracle expects exactly that many gate events
// (their error lines), no MAC-gap line, and the strict meta-MAC per file.
constexpr int kSDupGateEvents = 1;

// S-dup: complete-resumed or restart-complete; never a hang or a gap key; RO on the restart
// branch. RED signature: no fire and no completion (a hang).
bool runDupCell(StallScenario& sc)
{
    const long long limitMs = envStr("R6775_SDUP_PROFILE") == "long" ? 600000 : 170000;
    // Completed (resumed or restarted from 0) or a hang.
    (void)waitQuietShifted(
        sc,
        {"A"},
        silenceAnchor(sc),
        [&sc]()
        {
            const bool noFire = sc.firesOn("A").empty();
            return sc.finished("A") || sc.gateFailed("A") ||
                   (noFire && sc.firstOpen("A") &&
                    quietFor(sc, "A", silenceStart(sc, "A"), neverWindowOf(sc, "A")));
        },
        neverCap(sc, {"A"}, Clock::now(), limitMs));
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    const RoleFile a = sc.file("A");
    const auto fires = sc.firesOn("A");
    const auto inv = sc.events().invalidationsOf(a.urlh);
    std::string detail =
        "fires=" + std::to_string(fires.size()) + " invalidations=" + std::to_string(inv.size()) +
        " completed=" + (sc.completed("A") ? "1" : "0") +
        " gateEvents=" + std::to_string(sc.ro().integrity().gateEvents()) + "/" +
        std::to_string(kSDupGateEvents) + " " + serverFramesText(sc, "A", silenceStart(sc, "A"));
    if (fires.empty() && !sc.finished("A"))
    {
        return sc.report(Outcome::Red, "signature=HANG_NO_FIRE " + detail);
    }
    bool green = sc.completed("A");
    (void)waitAllFinished(sc, 120000);
    std::map<std::string, Clock::time_point> restartAt;
    std::set<std::string> restarted;
    if (!inv.empty())
    {
        // The restart branch: RO.
        (void)sc.recordRestart("A");
        restartAt["A"] = inv.front().t;
        restarted.insert("A");
        detail += " branch=restart";
    }
    else
    {
        detail += " branch=resumed";
    }
    const auto mo = sc.verify(restarted, /*requireAll=*/green, restartAt);
    detail += " MO=" + mo.str();
    green = green && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// ---------------------------------------------------------------------------------------------
// Unhonoured fires: the release grace, zero-window cells, slow honour
// ---------------------------------------------------------------------------------------------

// G_rel = clamp(2 F_send / R, 10 s, W_MAX) for the frame-size bounds [fLo, fHi] and the L2 rate
// of the fire (R = 0 or unknown: W_MAX for the upper bound, 10 s for the lower one).
std::pair<long long, long long> graceBoundsMs(const FireCheck& fc,
                                              const double fLo,
                                              const double fHi)
{
    const auto rp = lineFieldDouble(fc.l2, "Rp");
    const auto clampMs = [](const double ms)
    {
        return static_cast<long long>(ms < 10000.0 ? 10000.0 :
                                      ms > static_cast<double>(kWMaxMs) ?
                                                     static_cast<double>(kWMaxMs) :
                                                     ms);
    };
    if (!rp || *rp <= 0)
    {
        return {10000, kWMaxMs};
    }
    return {clampMs(2000.0 * fLo / *rp), clampMs(2000.0 * fHi / *rp)};
}

// L7 lines (unhonoured releases) of `urlh` in [from, to].
std::vector<ScopedWsCellLogEcho::KeygenLine> l7Lines(StallScenario& sc,
                                                     const std::string& urlh,
                                                     const Clock::time_point from,
                                                     const Clock::time_point to)
{
    std::vector<ScopedWsCellLogEcho::KeygenLine> out;
    for (const auto& l: sc.echo().lines(kL7Marker, from))
    {
        if (l.when <= to && lineField(l.text, "urlh") == urlh)
        {
            out.push_back(l);
        }
    }
    return out;
}

// S-pin-slowhonour: a send blocked for G_rel - 3 s returns with no L7 and its fire is void (the
// connection accepted the frame after the fire: no close, no requeue), then A progresses
// (phase 1); one blocked for G_rel + 3 s gets no L7 either (an unhonoured fire never
// releases while its worker is inside a send; counted until the heal + 3 s) and is void at its
// return too (phase 2). Both fires are on a blocked send: no episode, no L3. RED signatures:
// L7_IN_SEND (an L7 in phase 2: registered on a2-R64, the old release condition) and NO_FIRE (no
// fire at all: a1).
bool runSlowHonourCell(StallScenario& sc)
{
    const RoleFile a = sc.file("A");
    waitFiresOrNever(sc, {"A"}, 120000);
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    auto fires = sc.firesOn("A");
    if (fires.empty())
    {
        sc.heal("A");
        return sc.report(Outcome::Red,
                         "signature=NO_FIRE phase=none fires=0 " +
                             serverFramesText(sc, "A", silenceStart(sc, "A")));
    }
    // Phase 1: heal at t_f + G_lo - 3 s (G_lo with a 128 KiB frame: never later than G_rel - 3 s).
    const auto f1 =
        checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
    const auto g1 = graceBoundsMs(f1, 128.0 * 1024, 2.0 * kMiB);
    const auto heal1 = fires.front().t + Ms(g1.first - 3000);
    std::this_thread::sleep_until(heal1);
    sc.heal("A");
    const auto healed1 = Clock::now();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const auto l7p1 = l7Lines(sc, a.urlh, fires.front().t, Clock::now());
    const auto close1 = sc.events().closeOf(fires.front().conn, fires.front().t);
    const bool closed1 = close1 && msBetween(healed1, close1->t) <= 3000;
    const bool void1 =
        voidLinesOf(sc.echo(), fires.front().conn, healed1 - Ms(100), healed1 + Ms(2000)) > 0;
    const auto mp1 = checkProgress(fires.front(),
                                   fires.front(),
                                   a.tag,
                                   a.name,
                                   a.url,
                                   sc.e1(),
                                   sc.events(),
                                   sc.recorder(),
                                   a.urlh,
                                   a.fileno);
    std::string detail =
        "phase1{G=[" + std::to_string(g1.first) + "," + std::to_string(g1.second) +
        "]ms L7=" + std::to_string(l7p1.size()) + " void=" + (void1 ? "1" : "0") +
        " closeAfterHealMs=" + (close1 ? std::to_string(msBetween(healed1, close1->t)) : "never") +
        " MP=" + (mp1.ok ? "ok" : "FAIL") + "(" + mp1.detail + ")}";
    // Phase 2: re-arm once A advances again, then heal at t_f2 + G_hi + 3 s. MP of phase 1 is
    // measured from the heal (the send could not return earlier): a credit <= 15 s after it.
    (void)sc.waitFor(
        [&sc, &a]()
        {
            return sc.events().lastCredit(a.fileno).value_or(Clock::time_point{}) >
                   Clock::now() - std::chrono::seconds(2);
        },
        30000);
    const auto creditAfterHeal = sc.events().lastCredit(a.fileno);
    const bool mpFromHeal = creditAfterHeal && *creditAfterHeal > healed1 &&
                            msBetween(healed1, *creditAfterHeal) <= 15000;
    detail += " MPfromHeal=" + std::string(mpFromHeal ? "ok" : "FAIL");
    const bool phase1 = l7p1.empty() && void1 && !closed1 && mpFromHeal;
    // Phase 2 needs bytes left (L5): the app cap is kept through it (spec.capBps); a file that
    // finished first is a staging failure on that link, not a verdict (one verdict at any
    // link speed).
    if (sc.finished("A"))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "A finished before the phase-2 arm: " + detail);
        return false;
    }
    const auto rearmAt = Clock::now();
    SilenceSpec s2 = blockSilence("A", 0, ArmAt::Manual);
    sc.arm(s2);
    const AnchorFn fromRearm = [rearmAt](const std::string&)
    {
        return rearmAt;
    };
    (void)waitQuietShifted(
        sc,
        {"A"},
        fromRearm,
        [&sc, rearmAt]()
        {
            for (const auto& f: sc.firesOn("A"))
            {
                if (f.t > rearmAt)
                {
                    return true;
                }
            }
            return quietFor(sc, "A", rearmAt, neverWindowOf(sc, "A"));
        },
        [&sc]()
        {
            return neverWindowOf(sc, "A");
        });
    std::optional<Fire> second;
    for (const auto& f: sc.firesOn("A"))
    {
        if (f.t > rearmAt)
        {
            second = f;
            break;
        }
    }
    if (!second)
    {
        sc.heal("A");
        if (sc.finished("A"))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                            "A finished during phase 2 without a fire: " + detail);
            return false;
        }
        return sc.report(Outcome::RedOther,
                         detail + " phase2{nofire " + serverFramesText(sc, "A", rearmAt) + "}");
    }
    const auto f2 = checkFire(*second, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
    const auto g2 = graceBoundsMs(f2, 128.0 * 1024, 2.0 * kMiB);
    std::this_thread::sleep_until(second->t + Ms(g2.second + 3000));
    sc.heal("A");
    const auto healed2 = Clock::now();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const auto l7p2 = l7Lines(sc, a.urlh, second->t, healed2 + Ms(3000));
    const bool void2 =
        voidLinesOf(sc.echo(), second->conn, healed2 - Ms(100), healed2 + Ms(2000)) > 0;
    const auto close2 = sc.events().closeOf(second->conn, second->t);
    const bool closed2 = close2 && msBetween(healed2, close2->t) <= 3000;
    detail += " phase2{G=[" + std::to_string(g2.first) + "," + std::to_string(g2.second) +
              "]ms L7=" + std::to_string(l7p2.size()) + " void=" + (void2 ? "1" : "0") +
              " closed=" + (closed2 ? "1" : "0") + "}";
    if (!l7p2.empty())
    {
        (void)waitAllFinished(sc, 120000);
        return sc.report(Outcome::Red, "signature=L7_IN_SEND " + detail);
    }
    // Both fires were on a blocked send: no episode, no L3.
    long long maxEpisode = 0;
    for (const auto& l: sc.echo().lines(kL2Marker, sc.releasedAt()))
    {
        if (lineField(l.text, "urlh") == a.urlh)
        {
            maxEpisode =
                std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
        }
    }
    const std::size_t l3 = countLines(sc.echo(), kL3Marker, sc.releasedAt(), "urlh=" + a.urlh);
    detail += " maxEpisode=" + std::to_string(maxEpisode) + " L3=" + std::to_string(l3);
    bool green = phase1 && void2 && !closed2 && maxEpisode == 0 && l3 == 0;
    green = waitAllFinished(sc, 120000) && green;
    const auto mo = sc.verify({}, green);
    detail += " MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// Waits until A's pool rate is known (poolRateKnown: its credits since the release span >= 2.5 s,
// E1 at rateSrc=pool where the build publishes it), at most until 60 s after the release. False
// if A finished first or the time ran out; `state` gets the latest values seen.
bool waitPoolRateKnown(StallScenario& sc, const RoleFile& a, std::string& state)
{
    bool known = false;
    (void)sc.waitFor(
        [&]()
        {
            const auto last = sc.e1().last();
            known = last &&
                    poolRateKnown(sc.events(), last->s, a.urlh, a.fileno, sc.releasedAt(), state);
            return known || sc.finished("A");
        },
        std::max(0LL, kPoolRateGateTimeoutMs - msSince(sc.releasedAt())));
    return known && !sc.finished("A");
}

// S-pin-slowblock: a slow but live link on a platform whose send blocks until
// the whole frame is written. Once A's pool rate is known (C = 1; waitPoolRateKnown), every frame
// A starts writing is held inside its send (BLOCK-U; a send with nothing to write, or continuing a
// frame curl took in part, passes; the next generation is armed as a block ends, so the next
// frame, a reconnect's resend included, blocks again). The first kChasedBlocks blocks last
// w + 3 s, at most 9.5 s (the registered block stays below the 10 s floor of G_rel), w latched
// from the L2 of the fire the block produced (not from a later E1 sample, which may
// already show the rate the block itself halved): a chased block holds until its fire + 3 s,
// 9.5 s at most. The rate still reflects the faster link before the arm, so a fire lands inside
// the first blocks. Every later block keeps the length of the last chased one, a link of constant
// frame time: once the pool's rate reflects it, the window outgrows the block (the engagement
// gate below is therefore phase-dependent: only the first 2-3 blocks can catch a fire).
// (A block chasing w every time cannot last: with every frame slower than w the rate is at most a
// frame per block, so w >= 2 Bout / rate >= 2 blocks, and the blocks would grow towards W_MAX.)
// A fire on such a connection is no silent server: no episode (blocked send), and void once the
// send returns (the connection accepted bytes after it). Gated: A completes within limitMs, every
// fire on A is void (0 reason=ackstall closes of A after the arm), every fire is followed by a
// credit by the return of the next blocked send (with C = 1 the ack of frame k is read only
// when the send of frame k + 1 returns, so a credit cannot come between two fires of one block
// pair), 0 L3, 0 invalidations, 0 L7, MO.
// Validity (else INVALID_STAGING): the pool rate known within 60 s of the release; on the arms
// with a pinned watchdog the first block starts at E1 rateSrc=pool with w + 1.5 s below the 9.5 s
// block (a fire needs w plus one manager pass, and the engagement gate below checks it landed
// inside a block; block0WMs and block0MarginMs are printed) (the later blocks are judged on their
// fires' L2, never on an E1 sample read after their own credit). If the window at the gate does not
// leave one manager pass inside the block, the cell waits, while A still credits and has more than
// 10 MiB left, until it does; a valid window is taken at once (waiting grows the bytes in flight
// along the chunk lattice, typically 1.70 MB at the gate to 2.10 MB). Block 0 needs w < 8 s, i.e.
// Rp above about 426 kB/s at the gate (block0ConvergeMs and block0BoutB are printed).
// Engagement (else INVALID_NOT_ENGAGED): >= 3 blocks held for their full length, and on the arms
// with a pinned watchdog (a2, a2m) >= 1 fire inside a block (recorded as firesInBlock). One fire on
// a blocked send exercises every gated term below; a second one needs the pool's rate to outlast
// block 0 (2 x Bout / Rp below the 9.5 s block), and a block without a credit roughly halves that
// rate, so under load only the first block catches a fire.
// Recorded: fires, L2 sendBlocked=1 lines, void lines, the resends (requeued chunks, opcode-2
// duplicates), the fire intervals without a credit, E1 rateSrc/Rp of A's pool at each block
// start. Signatures: NO_COMPLETION, the registered RED of a2-S3 (the honour after the send's
// return discards the frame and its ack: the same chunks are resent until the limit); INVALIDATED
// (a fire counted as an episode: A restarts) and HONOURED (a fire closed the connection) are
// registered on no arm.
bool runSlowBlockedSendCell(StallScenario& sc, const long long limitMs)
{
    constexpr unsigned kChasedBlocks = 2;
    constexpr long long kMaxHoldMs = 9500;
    constexpr long long kFirePassMs = 1500; // block 0: w + one manager pass below kMaxHoldMs
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::string gate;
    if (!waitPoolRateKnown(sc, a, gate))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "the pool rate of A was not known before it finished or "
                                        "60 s after the release: " +
                                            gate);
        return false;
    }
    // If the window at the gate does not leave one manager pass inside the block, wait, while A
    // still credits and has more than 10 MiB left, until it does; a valid window is taken at once
    // (waiting grows the bytes in flight along the chunk lattice faster than a slow link's rate
    // estimate rises). The block-0 check below still decides.
    long long convergeMs = 0;
    if (armHasPinnedWatchdog(declaredArm()))
    {
        constexpr long long kMinLeftB = 10 * static_cast<long long>(kMiB);
        const auto c0 = Clock::now();
        (void)sc.waitFor(
            [&sc, &a]()
            {
                const auto last = sc.e1().last();
                const auto* f = last ? findFileByFileno(last->s, a.fileno) : nullptr;
                const auto* p = last ? poolOfUrlh(last->s, a.urlh, true) : nullptr;
                if (!f || !p || sc.finished("A"))
                {
                    return true;
                }
                const long long left = static_cast<long long>(a.size) -
                                       static_cast<long long>(f->confirmed) -
                                       static_cast<long long>(p->boutBytes);
                const auto w = pinnedWindowMs(last->s, a.urlh);
                return left <= kMinLeftB || (w && *w + kFirePassMs < kMaxHoldMs);
            },
            kPoolRateGateTimeoutMs);
        convergeMs = msSince(c0);
    }
    const bool requirePool = armHasPinnedWatchdog(declaredArm());
    const auto armAt = Clock::now();
    const long long w0Ms = ackStallW0Ms();
    long long fireWMs = 0; // the window of the latest fire on A
    const auto windowMs = [&sc, &a, w0Ms, &fireWMs]()
    {
        long long w = w0Ms;
        if (const auto last = sc.e1().last())
        {
            if (const auto* p = poolOfUrlh(last->s, a.urlh, true); p && p->rpBps > 0)
            {
                const double ms = 2000.0 * static_cast<double>(p->boutBytes) / p->rpBps;
                w = std::max(w, static_cast<long long>(std::min(ms, static_cast<double>(kWMaxMs))));
            }
        }
        return std::max(w, fireWMs);
    };
    std::vector<std::pair<Clock::time_point, Clock::time_point>> blockSpans;
    unsigned fullBlocks = 0;
    long long maxBlockMs = 0;
    long long frozenHoldMs = 0; // the length of every block after the chased ones
    std::size_t firesSeen = 0;
    std::string blockRates; // E1 rateSrc/Rp of A's pool at each block start
    std::string chasedW; // the L2 w (ms) of the fire of each chased block
    std::string stagingWhy;
    long long block0WMs = -1;
    long long block0BoutB = -1; // A's bytes in flight (E1) when block 0 started
    SilenceSpec block = blockSilence("A", 0, ArmAt::Manual);
    sc.arm(block);
    while (!sc.finished("A") && msSince(t0) < limitMs)
    {
        // Wait for the send that blocks in this generation.
        const auto started = sc.waitFor(
            [&sc, &a]()
            {
                return sc.finished("A") || urlSeamStats(a.url).blockWaits > 0;
            },
            30000);
        if (!started || sc.finished("A"))
        {
            break;
        }
        const auto blockedAt = Clock::now();
        const bool chased = blockSpans.size() < kChasedBlocks;
        std::string src;
        double rp = 0;
        if (const auto last = sc.e1().last())
        {
            if (const auto* p = poolOfUrlh(last->s, a.urlh, true))
            {
                src = p->rateSrc;
                rp = p->rpBps;
            }
        }
        blockRates += (blockRates.empty() ? "" : ",") + (src.empty() ? std::string("-") : src) +
                      "/" + std::to_string(std::llround(rp));
        // Block 0 only: the E1 window right after the gate (later blocks would read a rate their
        // own credits already changed).
        if (blockSpans.empty())
        {
            const long long wMs = windowMs();
            block0WMs = wMs;
            if (const auto last0 = sc.e1().last())
            {
                if (const auto* p0 = poolOfUrlh(last0->s, a.urlh, true))
                {
                    block0BoutB = static_cast<long long>(p0->boutBytes);
                }
            }
            if (requirePool && src != "pool")
            {
                stagingWhy =
                    "block 0 started at E1 rateSrc=" + (src.empty() ? std::string("-") : src);
                break;
            }
            // A fire needs w plus one manager pass inside the block (at most kMaxHoldMs).
            if (wMs + kFirePassMs >= kMaxHoldMs)
            {
                stagingWhy = "block 0 needs w + 1.5 s = " + std::to_string(wMs + kFirePassMs) +
                             " ms, not below the " + std::to_string(kMaxHoldMs) + " ms block";
                break;
            }
        }
        // Chased: hold until the block's fire + 3 s (w latched from its L2), 9.5 s at most; else
        // the frozen length.
        long long holdMs = chased ? kMaxHoldMs : frozenHoldMs;
        while (!sc.finished("A") && msSince(blockedAt) < holdMs && msSince(t0) < limitMs)
        {
            const auto fires = sc.firesOn("A");
            if (fires.size() > firesSeen)
            {
                firesSeen = fires.size();
                const auto& f = fires.back();
                if (const auto l2 = findL2(sc.echo(), f, armAt))
                {
                    if (const auto w = lineFieldInt(l2->text, "w"))
                    {
                        fireWMs = *w * 100;
                    }
                }
                if (chased && f.t >= blockedAt)
                {
                    holdMs = std::min(msBetween(blockedAt, f.t) + 3000, kMaxHoldMs);
                    chasedW += (chasedW.empty() ? "" : ",") + std::to_string(fireWMs);
                }
            }
            std::this_thread::sleep_for(Ms(20));
        }
        const auto blockEnd = Clock::now();
        blockSpans.emplace_back(blockedAt, blockEnd);
        if (msBetween(blockedAt, blockEnd) >= holdMs)
        {
            ++fullBlocks;
        }
        maxBlockMs = std::max(maxBlockMs, holdMs);
        if (chased)
        {
            frozenHoldMs = holdMs;
        }
        // A new generation ends this block and holds the next frame.
        sc.arm(block);
    }
    sc.heal("A");
    if (!stagingWhy.empty())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(
            InvalidCode::Staging,
            stagingWhy + " (" + gate + " at the arm; blocks=" + std::to_string(blockSpans.size()) +
                " blockRates=" + blockRates + ")");
        return false;
    }
    const bool completedInTime = sc.waitFor(
                                     [&sc]()
                                     {
                                         return sc.finished("A");
                                     },
                                     std::max(0LL, limitMs - msSince(t0))) &&
                                 sc.completed("A");

    // Fires, fires inside a block (on a blocked send), L2 sendBlocked=1, voids, closes, credits,
    // resends.
    const auto fires = sc.firesOn("A");
    unsigned firesInBlock = 0;
    unsigned l2SendBlocked = 0;
    unsigned firesWithoutCredit = 0;
    unsigned voidedFires = 0;
    const auto confirmedAt = [&sc, &a](const Clock::time_point t) -> std::optional<m_off_t>
    {
        const auto smp = sc.e1().lastBefore(t);
        const auto* e = smp ? findFileByTag(smp->s, a.tag) : nullptr;
        return e ? std::optional<m_off_t>(e->confirmed) : std::nullopt;
    };
    // The return of the next blocked send after `t` (the end of the next block that starts after
    // it), plus a sample period: when a fire's frame and its ack can have been read.
    const auto nextReturnAfter = [&blockSpans](const Clock::time_point t)
    {
        for (const auto& span: blockSpans)
        {
            if (span.first > t)
            {
                return span.second + Ms(1000);
            }
        }
        return Clock::now();
    };
    for (std::size_t i = 0; i < fires.size(); ++i)
    {
        const auto& f = fires[i];
        for (const auto& span: blockSpans)
        {
            if (f.t >= span.first && f.t <= span.second)
            {
                ++firesInBlock;
                break;
            }
        }
        if (const auto l2 = findL2(sc.echo(), f, sc.releasedAt()))
        {
            l2SendBlocked += lineFieldInt(l2->text, "sendBlocked").value_or(0) == 1 ? 1u : 0u;
        }
        // Void: a void line of the fired connection before the next fire on it (or now).
        const auto until = i + 1 < fires.size() ? fires[i + 1].t : Clock::now();
        voidedFires += voidLinesOf(sc.echo(), f.conn, f.t - Ms(100), until) > 0 ? 1u : 0u;
        // Credit at the next send's return: the confirmed bytes when the next blocked send
        // returned exceed those at the fire (a completed file counts as credited).
        const auto atFire = confirmedAt(f.t);
        const auto atReturn = confirmedAt(nextReturnAfter(f.t));
        const bool credited =
            (atFire && atReturn && *atReturn > *atFire) || (!atReturn && sc.completed("A"));
        firesWithoutCredit += credited ? 0u : 1u;
    }
    unsigned ackstallCloses = 0;
    for (const auto& c: sc.events().closes())
    {
        ackstallCloses += c.t >= armAt && c.urlh == a.urlh && c.reason == "ackstall" ? 1u : 0u;
    }
    const std::size_t voidLines = countLines(sc.echo(), kVoidMarker, armAt, "urlh=" + a.urlh);
    std::uint64_t requeues = 0;
    std::uint64_t requeuedBytes = 0;
    const std::string filenoField = "[fileno=" + std::to_string(a.fileno) + "]";
    for (const auto& l: sc.echo().lines(kRequeueMarker, armAt))
    {
        if (l.text.find(filenoField) != std::string::npos)
        {
            ++requeues;
            requeuedBytes += static_cast<std::uint64_t>(lineFieldInt(l.text, "len").value_or(0));
        }
    }
    m_off_t maxConfirmed = 0;
    for (const auto& smp: sc.e1().samples())
    {
        if (const auto* e = findFileByTag(smp.s, a.tag))
        {
            maxConfirmed = std::max(maxConfirmed, e->confirmed);
        }
    }
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const std::size_t l3 = countLines(sc.echo(), kL3Marker, sc.releasedAt(), "urlh=" + a.urlh);
    const auto l7 = l7Lines(sc, a.urlh, sc.releasedAt(), Clock::now());
    const auto atArm = confirmedAt(armAt);
    std::string detail =
        "blocks=" + std::to_string(blockSpans.size()) +
        " fullBlocks=" + std::to_string(fullBlocks) + " maxBlockMs=" + std::to_string(maxBlockMs) +
        " frozenBlockMs=" + std::to_string(frozenHoldMs) +
        " fires=" + std::to_string(fires.size()) + " firesInBlock=" + std::to_string(firesInBlock) +
        " l2SendBlocked=" + std::to_string(l2SendBlocked) +
        " voidedFires=" + std::to_string(voidedFires) + " voidLines=" + std::to_string(voidLines) +
        " ackstallCloses=" + std::to_string(ackstallCloses) +
        " firesWithoutCredit=" + std::to_string(firesWithoutCredit) +
        " requeues=" + std::to_string(requeues) + " requeuedB=" + std::to_string(requeuedBytes) +
        " confirmedAtArm=" + (atArm ? std::to_string(*atArm) : "-") +
        " maxConfirmed=" + std::to_string(maxConfirmed) + " size=" + std::to_string(a.size) +
        " L3=" + std::to_string(l3) + " invalidations=" + std::to_string(inv.size()) +
        " L7=" + std::to_string(l7.size()) + " completed=" + (completedInTime ? "1" : "0") +
        " wallMs=" + std::to_string(msSince(t0)) + " gate{" + gate + "} blockRates=" + blockRates +
        " chasedFireW=" + (chasedW.empty() ? std::string("-") : chasedW) +
        " block0WMs=" + std::to_string(block0WMs) + " block0MarginMs=" +
        (block0WMs < 0 ? std::string("-") : std::to_string(kMaxHoldMs - kFirePassMs - block0WMs)) +
        " block0ConvergeMs=" + std::to_string(convergeMs) +
        " block0BoutB=" + std::to_string(block0BoutB);

    // Engagement: blocks held for their full length; on the arms with a pinned watchdog, fires
    // that hit a blocked worker. Each generation resets the seam's own counters.
    const Arm arm = declaredArm();
    const bool watchdogArm = armHasPinnedWatchdog(arm);
    const auto invalid = sc.validity("A");
    if (fullBlocks < 3 || (watchdogArm && firesInBlock < 1) ||
        (invalid && invalid->first != InvalidCode::NotEngaged))
    {
        sc.cleanup();
        ADD_FAILURE() << (invalid && invalid->first != InvalidCode::NotEngaged ?
                              invalidMessage(invalid->first, invalid->second) :
                              invalidMessage(
                                  InvalidCode::NotEngaged,
                                  "engagement fullBlocks>=3" +
                                      std::string(watchdogArm ? " firesInBlock>=1" : "") +
                                      " not met: " + detail));
        return false;
    }
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);

    if (!inv.empty() || l3 > 0)
    {
        (void)sc.recordRestart("A");
        std::map<std::string, Clock::time_point> restartAt;
        if (!inv.empty())
        {
            restartAt["A"] = inv.front().t;
        }
        (void)waitAllFinished(sc, 120000);
        const auto mo = sc.verify({"A"}, /*requireAll=*/false, restartAt);
        return sc.report(Outcome::RedOther,
                         "signature=INVALIDATED " + detail + " MO+RO=" + mo.str());
    }
    const bool everyFireVoid = ackstallCloses == 0 && voidedFires == fires.size();
    bool green = completedInTime && l7.empty() && everyFireVoid && firesWithoutCredit == 0;
    const auto mo = sc.verify({}, /*requireAll=*/completedInTime);
    detail += " MO=" + mo.str();
    green = green && mo.ok;
    if (!completedInTime)
    {
        return sc.report(Outcome::Red, "signature=NO_COMPLETION " + detail);
    }
    if (ackstallCloses > 0)
    {
        return sc.report(Outcome::RedOther, "signature=HONOURED " + detail);
    }
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// ---------------------------------------------------------------------------------------------
// A chunk staged after an idle period, on a healthy server (the staging term of the stall clock)
// ---------------------------------------------------------------------------------------------

// The window of the pinned pool of `urlh` from the latest E1 sample (W0 without a pool rate).
long long poolWindowMs(StallScenario& sc, const std::string& urlh)
{
    long long w = ackStallW0Ms();
    if (const auto last = sc.e1().last())
    {
        if (const auto* p = poolOfUrlh(last->s, urlh, true); p && p->rpBps > 0)
        {
            const double ms = 2000.0 * static_cast<double>(p->boutBytes) / p->rpBps;
            w = std::max(w, static_cast<long long>(std::min(ms, static_cast<double>(kWMaxMs))));
        }
    }
    return w;
}

struct IdleThenSendOps
{
    // Starts the idle period of A (lower the cap, pause, quota hold).
    std::function<bool()> hold;
    // Ends it; empty: the next send comes by itself (a cap grant).
    std::function<bool()> resume;
    // After the blocked send (e.g. lift the cap again).
    std::function<void()> afterBlock;
    // The idle period lasts at least holdWindows windows before resume() (0: no wait).
    int holdWindows = 0;
};

// A healthy target (C = 1) whose connection stays open with nothing in flight for longer than
// its window, then stages a chunk: the first frame after the idle period is held inside its send
// for 0.5 s (BLOCK-U), so a manager pass sees the staged chunk on stamps as old as the idle
// period. The stall clock of a pinned pool starts at the staging: no fire.
// Gated: 0 fires on A from the hold on, 0 L3, MP (a credit <= 15 s after the block), completion
// within limitMs, MO. Validity (else INVALID_NOT_ENGAGED): A's pool drained after the hold, the
// idle period (drained -> blocked send) lasted longer than the window, on the same connection
// (no open of A's URL in between), and the block engaged.
// RED signature (stall clock without the staging term): FIRE_AFTER_IDLE.
bool runIdleThenSendCell(StallScenario& sc, const IdleThenSendOps& ops, const long long limitMs)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::string gate;
    if (!waitPoolRateKnown(sc, a, gate))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "the pool rate of A was not known before it finished or "
                                        "60 s after the release: " +
                                            gate);
        return false;
    }
    const auto holdAt = Clock::now();
    if (!ops.hold())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging, "the hold of A failed");
        return false;
    }
    // Drained: A's pool keeps an OPEN connection with nothing in flight (E1).
    std::optional<Clock::time_point> drainedAt;
    (void)sc.waitFor(
        [&sc, &a, holdAt, &drainedAt]()
        {
            const auto last = sc.e1().last();
            if (!last || last->t < holdAt)
            {
                return false;
            }
            const auto* p = poolOfUrlh(last->s, a.urlh, true);
            if (p && p->openConns > 0 && p->boutBytes == 0)
            {
                drainedAt = last->t;
                return true;
            }
            return false;
        },
        60000);
    const long long wMs = poolWindowMs(sc, a.urlh);
    if (drainedAt && ops.holdWindows > 0)
    {
        std::this_thread::sleep_until(*drainedAt + Ms(ops.holdWindows * wMs));
    }
    sc.arm(blockSilence("A", 500, ArmAt::Manual));
    const bool resumed = !ops.resume || ops.resume();
    const bool blocked = resumed &&
                         sc.waitFor(
                             [&sc, &a]()
                             {
                                 return sc.finished("A") || urlSeamStats(a.url).blockWaits > 0;
                             },
                             90000) &&
                         urlSeamStats(a.url).blockWaits > 0;
    const auto blockedAt = Clock::now();
    std::this_thread::sleep_for(Ms(1500)); // the 0.5 s block, its return and the next passes
    sc.heal("A");
    if (ops.afterBlock)
    {
        ops.afterBlock();
    }
    const long long idleMs = drainedAt ? msBetween(*drainedAt, blockedAt) : -1;
    const auto reopens = sc.events().opensOf(a.urlh, holdAt, blockedAt);
    std::string detail = "wMs=" + std::to_string(wMs) + " idleMs=" + std::to_string(idleMs) +
                         " reopens=" + std::to_string(reopens.size()) +
                         " blocked=" + (blocked ? "1" : "0");
    if (!drainedAt || !blocked || idleMs <= wMs || !reopens.empty())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "idle period > w on one connection, then a blocked "
                                        "frame, not met: " +
                                            detail);
        return false;
    }
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    // MP: a credit <= 15 s after the block.
    const bool mp = sc.waitFor(
        [&sc, &a, blockedAt]()
        {
            const auto lc = sc.events().lastCredit(a.fileno);
            return lc && *lc > blockedAt;
        },
        15000);
    const bool completedInTime = sc.waitFor(
                                     [&sc]()
                                     {
                                         return sc.finished("A");
                                     },
                                     std::max(0LL, limitMs - msSince(t0))) &&
                                 sc.completed("A");
    std::vector<Fire> fires;
    for (const auto& f: sc.firesOn("A"))
    {
        if (f.t >= holdAt)
        {
            fires.push_back(f);
        }
    }
    std::string fireText;
    for (const auto& f: fires)
    {
        if (const auto l2 = findL2(sc.echo(), f, holdAt))
        {
            fireText += " fire{dtBlockMs=" + std::to_string(msBetween(blockedAt, f.t)) +
                        " staged=" + lineField(l2->text, "staged") +
                        " age=" + lineField(l2->text, "age") + " w=" + lineField(l2->text, "w") +
                        " episode=" + lineField(l2->text, "episode") + "}";
        }
    }
    const std::size_t l3 = countLines(sc.echo(), kL3Marker, sc.releasedAt(), "urlh=" + a.urlh);
    detail += " fires=" + std::to_string(fires.size()) + fireText + " L3=" + std::to_string(l3) +
              " MP=" + (mp ? "ok" : "FAIL") + " completed=" + (completedInTime ? "1" : "0") +
              " wallMs=" + std::to_string(msSince(t0));
    const auto mo = sc.verify({}, /*requireAll=*/completedInTime);
    detail += " MO=" + mo.str();
    if (!fires.empty())
    {
        return sc.report(Outcome::Red, "signature=FIRE_AFTER_IDLE " + detail);
    }
    const bool green = l3 == 0 && mp && completedInTime && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// FP-slow-relay: a real slow uplink with no packet loss. Once A's pool rate is
// known (the fast link before), A's tunnels are switched to a rate-limited Forward
// (rateBps per tunnel) until A confirmed slowBytes more or slowMs elapsed, then the link is fast
// again. Where a send blocks until the whole frame is written (Windows), a frame takes longer
// than the window until the pool's rate reflects the slow link: fires inside the send, void
// once it returns. Elsewhere the kernel takes the frame in pieces: no fire.
// Gated: completion within limitMs, 0 L3, 0 invalidations, 0 L7, the confirmed bytes advance
// between consecutive fires (Windows: except one void fire that continues the previous fire's
// stall inside the next blocked frame, sendBlocked=1 sameStall=1, counted as
// firesContinuingBlockedStall; a second consecutive one is counted), MO; on Linux and macOS 0
// fires. Validity (else NOT_ENGAGED): the
// relay arm applied, A's tunnels carried at most 1.5 x rateBps while slow, and where the build
// publishes a pinned window, E1 showed A's pool at rateSrc=pool with bytes in flight while slow
// (0 fires at a cold window test nothing). Validity (else INVALID_STAGING; Linux and macOS):
// a fire on a link whose accept cadence, the longest gap between two send-accepts on A's
// connection while slow (E1), exceeded W0 / 3 judges the link, not the product: "the kernel takes
// the frame in pieces" is the registered shape, a cadence near W0 is another link (on macOS
// loopback the relay's 8 KB/s reader leaves no byte accepted for more than 30 s, so the cell runs
// there only extended-local). A fire within that cadence stays RED (a product question).
// Recorded: E1 rateSrc and w of A's pool at every sample of the slow phase, maxAcceptGapMs. RED
// signatures: NO_COMPLETION, INVALIDATED.
bool runSlowRelayCell(StallScenario& sc,
                      ::sdk_test::SilentRelay& relay,
                      const std::uint64_t rateBps,
                      const std::uint64_t slowBytes,
                      const long long slowMs,
                      const long long limitMs)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::string gate;
    if (!waitPoolRateKnown(sc, a, gate))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "the pool rate of A was not known before it finished or "
                                        "60 s after the release: " +
                                            gate);
        return false;
    }
    const auto confirmedNow = [&sc, &a]() -> m_off_t
    {
        const auto last = sc.e1().last();
        const auto* e = last ? findFileByTag(last->s, a.tag) : nullptr;
        return e ? e->confirmed : 0;
    };
    const auto tunnelBytes = [&relay]()
    {
        std::uint64_t n = 0;
        for (const auto& t: relay.tunnels())
        {
            n += t.forwardRateBps ? t.clientBytesRead : 0;
        }
        return n;
    };
    ::sdk_test::RelayArm slow;
    slow.mode = ::sdk_test::RelayMode::Forward;
    slow.forwardRateBps = rateBps;
    const auto slowAt = Clock::now();
    const m_off_t confirmedAtSlow = confirmedNow();
    sc.arm(relaySilence("A", slow, /*healOnFire=*/false, ArmAt::Manual));
    std::this_thread::sleep_for(Ms(500));
    const std::uint64_t bytesAtSlow = tunnelBytes();
    (void)sc.waitFor(
        [&]()
        {
            return sc.finished("A") ||
                   confirmedNow() - confirmedAtSlow >= static_cast<m_off_t>(slowBytes);
        },
        slowMs);
    const long long slowForMs = msSince(slowAt);
    const std::uint64_t slowTunnelBytes = tunnelBytes() - bytesAtSlow;
    const m_off_t confirmedWhileSlow = confirmedNow() - confirmedAtSlow;
    // The accept cadence while slow: the oldest send-accept age E1 saw on A's OPEN connections.
    long long maxAcceptGapMs = -1;
    for (const auto& smp: sc.e1().samples())
    {
        if (smp.t < slowAt + Ms(1000) || smp.t > Clock::now())
        {
            continue;
        }
        if (const auto* p = poolOfUrlh(smp.s, a.urlh, true))
        {
            for (const auto& c: p->conns)
            {
                if (c.readyState == 1 && c.lastSendAgeDs >= 0)
                {
                    maxAcceptGapMs =
                        std::max(maxAcceptGapMs, static_cast<long long>(c.lastSendAgeDs) * 100);
                }
            }
        }
    }
    if (auto* t = sc.targeting())
    {
        t->deactivate(a.url);
    }
    relay.resume();
    const bool completedInTime = sc.waitFor(
                                     [&sc]()
                                     {
                                         return sc.finished("A");
                                     },
                                     std::max(0LL, limitMs - msSince(t0))) &&
                                 sc.completed("A");
    const double slowRate = slowForMs > 0 ? 1000.0 * static_cast<double>(slowTunnelBytes) /
                                                static_cast<double>(slowForMs) :
                                            0;
    const auto fires = sc.firesOn("A");
    unsigned firesWithoutCredit = 0;
    unsigned firesContinuingBlockedStall = 0;
    unsigned voidedFires = 0;
#ifdef _WIN32
    bool prevContinued = false; // the previous fire was itself excused
#endif
    std::optional<m_off_t> prevConfirmed;
    for (std::size_t i = 0; i < fires.size(); ++i)
    {
        const auto smp = sc.e1().lastBefore(fires[i].t);
        const auto* e = smp ? findFileByTag(smp->s, a.tag) : nullptr;
        const auto until = i + 1 < fires.size() ? fires[i + 1].t : Clock::now();
        const bool voided = voidLinesOf(sc.echo(), fires[i].conn, fires[i].t - Ms(100), until) > 0;
        voidedFires += voided ? 1u : 0u;
        bool continuesBlockedStall = false;
#ifdef _WIN32
        // Schannel blocks the send for a whole frame (1 MiB at 8 KB/s: about 131 s), and the
        // worker reads inbound frames only between sends, so the previous chunk's ack cannot be
        // read before this frame returns. A void fire that continues the previous fire's stall
        // inside the next blocked frame (sendBlocked=1 sameStall=1) is not a fire without credit.
        // Only one in a row: the worker reads after the second frame, so a second consecutive
        // continuing fire is counted.
        if (voided && !prevContinued)
        {
            if (const auto l2 = findL2(sc.echo(), fires[i], sc.releasedAt()))
            {
                continuesBlockedStall = lineFieldInt(l2->text, "sendBlocked").value_or(0) == 1 &&
                                        lineFieldInt(l2->text, "sameStall").value_or(0) == 1;
            }
        }
#endif
        const bool noCredit = e && prevConfirmed && e->confirmed <= *prevConfirmed;
        if (noCredit)
        {
            ++(continuesBlockedStall ? firesContinuingBlockedStall : firesWithoutCredit);
        }
#ifdef _WIN32
        prevContinued = noCredit && continuesBlockedStall;
#endif
        if (e)
        {
            prevConfirmed = e->confirmed;
        }
    }
    unsigned ackstallCloses = 0;
    for (const auto& c: sc.events().closes())
    {
        ackstallCloses += c.t >= slowAt && c.urlh == a.urlh && c.reason == "ackstall" ? 1u : 0u;
    }
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const std::size_t l3 = countLines(sc.echo(), kL3Marker, sc.releasedAt(), "urlh=" + a.urlh);
    const auto l7 = l7Lines(sc, a.urlh, sc.releasedAt(), Clock::now());
    std::string detail =
        "rateBps=" + std::to_string(rateBps) + " slowForMs=" + std::to_string(slowForMs) +
        " slowTunnelBps=" + std::to_string(std::llround(slowRate)) +
        " confirmedWhileSlow=" + std::to_string(confirmedWhileSlow) +
        " fires=" + std::to_string(fires.size()) + " voidedFires=" + std::to_string(voidedFires) +
        " ackstallCloses=" + std::to_string(ackstallCloses) +
        " firesWithoutCredit=" + std::to_string(firesWithoutCredit) + " L3=" + std::to_string(l3) +
        " invalidations=" + std::to_string(inv.size()) + " L7=" + std::to_string(l7.size()) +
        " completed=" + (completedInTime ? "1" : "0") + " wallMs=" + std::to_string(msSince(t0)) +
        " maxAcceptGapMs=" + std::to_string(maxAcceptGapMs) +
        " w0Ms=" + std::to_string(ackStallW0Ms());
    detail += " firesContinuingBlockedStall=" + std::to_string(firesContinuingBlockedStall);
    const auto slowEnd = slowAt + Ms(slowForMs);
    const auto windowEngaged = poolWindowEngaged(sc.e1(), a.urlh, slowAt, slowEnd);
    detail += std::string(" poolWindow=") +
              (windowEngaged ? (*windowEngaged ? "engaged" : "cold") : "unpublished") +
              " e1w=" + pinnedWindowTimeline(sc.e1(), a.urlh, slowAt, slowEnd);
    std::string why;
    const bool relayValid = relay.validity(&why) == ::sdk_test::RelayValidity::Valid;
    if (!relayValid || slowTunnelBytes == 0 || slowRate > 1.5 * static_cast<double>(rateBps))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "rate-limited forward not engaged (" + why +
                                            "): " + detail);
        return false;
    }
    if (windowEngaged && !*windowEngaged)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "no E1 sample of A's pool at rateSrc=pool with bytes in "
                                        "flight while slow: " +
                                            detail);
        return false;
    }
#ifndef _WIN32
    if (!fires.empty() && maxAcceptGapMs > ackStallW0Ms() / 3)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "fires on a link whose accept cadence (maxAcceptGapMs) "
                                        "exceeded W0 / 3: not the registered shape: " +
                                            detail);
        return false;
    }
#endif
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    if (!inv.empty() || l3 > 0)
    {
        (void)sc.recordRestart("A");
        std::map<std::string, Clock::time_point> restartAt;
        if (!inv.empty())
        {
            restartAt["A"] = inv.front().t;
        }
        const auto mo = sc.verify({"A"}, /*requireAll=*/false, restartAt);
        return sc.report(Outcome::Red, "signature=INVALIDATED " + detail + " MO+RO=" + mo.str());
    }
    const auto mo = sc.verify({}, /*requireAll=*/completedInTime);
    detail += " MO=" + mo.str();
    if (!completedInTime)
    {
        return sc.report(Outcome::Red, "signature=NO_COMPLETION " + detail);
    }
#ifdef _WIN32
    // On real Schannel a frame outlasts G_rel after the abrupt slowdown, but a
    // fire on a worker inside its send never releases the turn: 0 L7 (also after the send
    // returns), every fire sendBlocked=1 and void, no ackstall close (0 L3 below).
    unsigned sendBlockedFires = 0;
    for (const auto& f: fires)
    {
        if (const auto l2 = findL2(sc.echo(), f, sc.releasedAt()))
        {
            sendBlockedFires += lineFieldInt(l2->text, "sendBlocked").value_or(0) == 1 ? 1u : 0u;
        }
    }
    const bool firesOk = firesWithoutCredit == 0 && voidedFires == fires.size() &&
                         sendBlockedFires == fires.size() && ackstallCloses == 0;
#else
    // Linux and macOS (registered with W0 = 30 s, see FP_SlowRelay): 0 fires.
    const bool firesOk = fires.empty();
#endif
    const bool green = firesOk && l7.empty() && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// r67d (rule D): a slow link after a heal. A's pool rate is known (pool); its tunnels are held
// (absorbed) until the first fire, and the connections opened after that fire go through the
// relay at rateBps until slowBytes more are confirmed or slowMs passed; then the link is fast.
// The reconnects opened after the fire, so they are not left from it and keep the pool's window:
// after the first fire's pass, 0 fires that were not found void, 0 L3, 0 invalidations, 0 L7; A
// completes; MO. INVALID: no rate, no fire on the hold, the slow forward not engaged, or (not
// Windows) fires on a link whose accept gaps exceeded W0 / 3 (FP_SlowRelay's shape rule).
bool runSlowAfterHealCell(StallScenario& sc,
                          ::sdk_test::SilentRelay& relay,
                          const std::uint64_t rateBps,
                          const std::uint64_t slowBytes,
                          const long long slowMs,
                          const long long limitMs)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::string gate;
    if (!waitPoolRateKnown(sc, a, gate))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "the pool rate of A was not known before it finished or "
                                        "60 s after the release: " +
                                            gate);
        return false;
    }
    ::sdk_test::RelayArm slow;
    slow.mode = ::sdk_test::RelayMode::Forward;
    slow.forwardRateBps = rateBps;
    SilenceSpec hold =
        relaySilence("A",
                     relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll),
                     /*healOnFire=*/true,
                     ArmAt::Manual);
    hold.relayAfterHeal = slow;
    sc.arm(hold);
    const bool held = sc.waitFor(
        [&sc]()
        {
            return !sc.firesOn("A").empty() || sc.finished("A");
        },
        180000);
    const auto holdFires = sc.firesOn("A");
    if (!held || holdFires.empty())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "no fire on A's held tunnels within 180 s");
        return false;
    }
    const auto healAt = holdFires.front().t;
    const auto confirmedNow = [&sc, &a]() -> m_off_t
    {
        const auto last = sc.e1().last();
        const auto* e = last ? findFileByTag(last->s, a.tag) : nullptr;
        return e ? e->confirmed : 0;
    };
    const auto slowTunnelBytes = [&relay]()
    {
        std::uint64_t n = 0;
        for (const auto& t: relay.tunnels())
        {
            n += t.forwardRateBps ? t.clientBytesRead : 0;
        }
        return n;
    };
    const m_off_t confirmedAtHeal = confirmedNow();
    (void)sc.waitFor(
        [&]()
        {
            return sc.finished("A") ||
                   confirmedNow() - confirmedAtHeal >= static_cast<m_off_t>(slowBytes);
        },
        slowMs);
    const long long slowForMs = msSince(healAt);
    const std::uint64_t slowBytesSent = slowTunnelBytes();
    const m_off_t confirmedWhileSlow = confirmedNow() - confirmedAtHeal;
    long long maxAcceptGapMs = -1;
    for (const auto& smp: sc.e1().samples())
    {
        const auto* p = smp.t >= healAt + Ms(1000) ? poolOfUrlh(smp.s, a.urlh, true) : nullptr;
        for (const auto& c: p ? p->conns : std::vector<Snapshot::Conn>{})
        {
            if (c.readyState == 1 && c.lastSendAgeDs >= 0)
            {
                maxAcceptGapMs =
                    std::max(maxAcceptGapMs, static_cast<long long>(c.lastSendAgeDs) * 100);
            }
        }
    }
    if (auto* t = sc.targeting())
    {
        t->deactivate(a.url);
    }
    relay.resume();
    const bool completedInTime = sc.waitFor(
                                     [&sc]()
                                     {
                                         return sc.finished("A");
                                     },
                                     std::max(0LL, limitMs - msSince(t0))) &&
                                 sc.completed("A");
    const auto fires = sc.firesOn("A");
    unsigned afterHeal = 0;
    unsigned voidedAfterHeal = 0;
    for (std::size_t i = 0; i < fires.size(); ++i)
    {
        if (msBetween(healAt, fires[i].t) <= kSamePassMs)
        {
            continue;
        }
        ++afterHeal;
        const auto until = i + 1 < fires.size() ? fires[i + 1].t : Clock::now();
        voidedAfterHeal +=
            voidLinesOf(sc.echo(), fires[i].conn, fires[i].t - Ms(100), until) > 0 ? 1u : 0u;
    }
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const std::size_t l3 = countLines(sc.echo(), kL3Marker, sc.releasedAt(), "urlh=" + a.urlh);
    const auto l7 = l7Lines(sc, a.urlh, sc.releasedAt(), Clock::now());
    const double slowRate = slowForMs > 0 ? 1000.0 * static_cast<double>(slowBytesSent) /
                                                static_cast<double>(slowForMs) :
                                            0;
    std::string detail =
        "rateBps=" + std::to_string(rateBps) + " holdFires=" + std::to_string(holdFires.size()) +
        " slowForMs=" + std::to_string(slowForMs) +
        " slowTunnelBps=" + std::to_string(std::llround(slowRate)) +
        " confirmedWhileSlow=" + std::to_string(confirmedWhileSlow) +
        " firesAfterHeal=" + std::to_string(afterHeal) +
        " voidedAfterHeal=" + std::to_string(voidedAfterHeal) + " L3=" + std::to_string(l3) +
        " invalidations=" + std::to_string(inv.size()) + " L7=" + std::to_string(l7.size()) +
        " completed=" + (completedInTime ? "1" : "0") + " wallMs=" + std::to_string(msSince(t0)) +
        " maxAcceptGapMs=" + std::to_string(maxAcceptGapMs) +
        " w0Ms=" + std::to_string(ackStallW0Ms()) +
        " e1w=" + pinnedWindowTimeline(sc.e1(), a.urlh, healAt, healAt + Ms(slowForMs));
    std::string why;
    if (relay.validity(&why) != ::sdk_test::RelayValidity::Valid || slowBytesSent == 0 ||
        slowRate > 1.5 * static_cast<double>(rateBps))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "rate-limited forward after the heal not engaged (" + why +
                                            "): " + detail);
        return false;
    }
#ifndef _WIN32
    if (afterHeal > voidedAfterHeal && maxAcceptGapMs > ackStallW0Ms() / 3)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "fires on a link whose accept cadence (maxAcceptGapMs) "
                                        "exceeded W0 / 3: not the registered shape: " +
                                            detail);
        return false;
    }
#endif
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    const auto mo = sc.verify({}, /*requireAll=*/completedInTime);
    detail += " MO=" + mo.str();
    const bool green = afterHeal == voidedAfterHeal && l3 == 0 && inv.empty() && l7.empty() &&
                       completedInTime && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// Sets the turn limit of an admitted restored upload (ds) for its lifetime.
class ScopedTurnLimit
{
public:
    explicit ScopedTurnLimit(const ::mega::dstime turnMaxDs)
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedTurnMaxDs = [turnMaxDs](::mega::dstime& v)
        {
            v = turnMaxDs;
        };
    }

    ~ScopedTurnLimit()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedTurnMaxDs = nullptr;
    }

    ScopedTurnLimit(const ScopedTurnLimit&) = delete;
    ScopedTurnLimit& operator=(const ScopedTurnLimit&) = delete;
};

// The first L1 line of `verb` ("admit", "wait", "release") for `urlh` since `since` that contains
// `alsoContains`.
std::optional<ScopedWsCellLogEcho::KeygenLine> l1Line(StallScenario& sc,
                                                      const std::string& verb,
                                                      const std::string& urlh,
                                                      const Clock::time_point since,
                                                      const std::string& alsoContains = {})
{
    for (const auto& l: sc.echo().lines("[WsAdmit] " + verb + " urlh=" + urlh, since))
    {
        if (alsoContains.empty() || l.text.find(alsoContains) != std::string::npos)
        {
            return l;
        }
    }
    return std::nullopt;
}

// The send-stuck window of the MR zero-window cells: a holder inside a send with no
// progress gives its turn away (L1 release reason=turn sendStuck=1) after kPinWindowMaxDs (10 min);
// the MR variants shorten it to 60 s through MegaTestHooks::onWsSendStuckWindowDs, the EXT variants
// keep the product's 10 min.
constexpr ::mega::dstime kZwStuckHookDs = 600;

// Whether MegaTestHooks has onWsSendStuckWindowDs (the product's c0 from r65 a0c8392db0 on): these
// cells also compile on a tree whose c0 predates it, where the hook is simply not set.
template<typename H, typename = void>
struct HasSendStuckWindowHook: std::false_type
{};

template<typename H>
struct HasSendStuckWindowHook<H, std::void_t<decltype(std::declval<H&>().onWsSendStuckWindowDs)>>:
    std::true_type
{};

// Sets the send-stuck window (ds) for its lifetime, where the product has the hook.
class ScopedSendStuckWindow
{
public:
    explicit ScopedSendStuckWindow(const ::mega::dstime windowDs)
    {
        set(::mega::globalMegaTestHooks, windowDs, true);
    }

    ~ScopedSendStuckWindow()
    {
        set(::mega::globalMegaTestHooks, 0, false);
    }

    ScopedSendStuckWindow(const ScopedSendStuckWindow&) = delete;
    ScopedSendStuckWindow& operator=(const ScopedSendStuckWindow&) = delete;

    static constexpr bool available()
    {
        return HasSendStuckWindowHook<::mega::MegaTestHooks>::value;
    }

private:
    template<typename H>
    static void set(H& hooks, const ::mega::dstime windowDs, const bool install)
    {
        if constexpr (HasSendStuckWindowHook<H>::value)
        {
            std::lock_guard<std::mutex> g(hooks.mMutex);
            if (install)
            {
                hooks.onWsSendStuckWindowDs = [windowDs](::mega::dstime& v)
                {
                    v = windowDs;
                };
            }
            else
            {
                hooks.onWsSendStuckWindowDs = nullptr;
            }
        }
        else
        {
            (void)hooks;
            (void)windowDs;
            (void)install;
        }
    }
};

// The fires on a role's URL since the restore's release: StallEvents records from setUp, so a
// fire in the staging session (a class pool that carried the URL before the quit) is not one.
std::vector<Fire> firesSinceRelease(StallScenario& sc, const std::string& id)
{
    std::vector<Fire> out;
    for (const auto& f: sc.firesOn(id))
    {
        if (f.t >= sc.releasedAt())
        {
            out.push_back(f);
        }
    }
    return out;
}

// The send-stuck window of a zero-window cell: hooked 60 s, else the product's 10 min.
long long zwStuckWindowMs(const bool stuckHooked)
{
    return stuckHooked ? static_cast<long long>(kZwStuckHookDs) * 100 : kWMaxMs;
}

// The time a zero-window cell allows for the turn release of a stuck target, from its fire: the
// send-stuck window plus passes.
long long zwTurnBudgetMs(const bool stuckHooked)
{
    return zwStuckWindowMs(stuckHooked) + 30000;
}

// C9 (after the heal): the target's send returned (a void line of its URL); when it had yielded,
// it is admitted again <= 5 s after the later of that void and its class becoming free (the
// class's last L1 release before that admission); it completes. RED: HEAL_NOT_RESUMED.
struct HealResume
{
    bool readmitNeeded = true;
    std::optional<Clock::time_point> voidAt;
    std::optional<Clock::time_point> readmitAt;
    long long readmitLatencyMs = -1;
    bool completed = false;

    bool ok() const
    {
        return voidAt && completed &&
               (!readmitNeeded ||
                (readmitAt && readmitLatencyMs >= 0 && readmitLatencyMs <= 5000 + 200));
    }

    std::string text() const
    {
        return std::string(ok() ? "" : "signature=HEAL_NOT_RESUMED ") +
               "voided=" + (voidAt ? "1" : "0") +
               " readmitted=" + (readmitNeeded ? (readmitAt ? "1" : "0") : "n/a") +
               " readmitLatencyMs=" + std::to_string(readmitLatencyMs) +
               " completed=" + (completed ? "1" : "0");
    }
};

HealResume healResume(StallScenario& sc,
                      const std::string& id,
                      const Clock::time_point healedAt,
                      const bool readmit)
{
    HealResume h;
    h.readmitNeeded = readmit;
    const RoleFile f = sc.file(id);
    for (const auto& l: sc.echo().lines(kVoidMarker, healedAt - Ms(100)))
    {
        if (lineField(l.text, "urlh") == f.urlh)
        {
            h.voidAt = l.when;
            break;
        }
    }
    if (const auto adm = l1Line(sc, "admit", f.urlh, healedAt); adm && readmit)
    {
        h.readmitAt = adm->when;
        auto ref = h.voidAt.value_or(healedAt);
        for (const auto& x: l1Lines(sc.echo(), sc.releasedAt()))
        {
            if (x.verb == "release" && x.cls == f.cls && x.urlh != f.urlh && x.t <= adm->when)
            {
                ref = std::max(ref, x.t);
            }
        }
        h.readmitLatencyMs = msBetween(ref, adm->when);
    }
    h.completed = sc.completed(id);
    return h;
}

// The Windows zero-window gap on a seam or the relay: the target's worker stays
// blocked in its send; the fire is not honoured and no longer releases the slot (0 L7: a worker
// inside a send never releases the slot); instead the stuck holder gives its class's turn away (L1
// "release ... reason=turn sendStuck=1" once it had no progress for the send-stuck window: 10 min,
// hooked to 60 s in the MR variants) and the next file of the class is admitted (MQ) and
// completes; the target is not re-admitted while it stays blocked. Then the cell heals it: its
// fire is void, it is admitted again and completes; MO on every file. Validity: an L2 on the
// target before its turn release (else INVALID_STAGING: the yield was not the one under test).
// RED signatures: NO_FIRE_TARGET_BLOCKED (no fire on any target) and SLOT_HELD (no turn release
// within the budget; registered on a2-stuck for the unhooked variants). `stuck` targets block
// until the turn passed; `next` maps a target to the file that must pass its slot.
bool runZeroWindowCell(StallScenario& sc,
                       const std::vector<std::string>& stuck,
                       const std::map<std::string, std::string>& next,
                       const bool stuckHooked)
{
    waitFiresOrNever(sc, stuck, 150000);
    for (const auto& id: stuck)
    {
        CELLSB_REQUIRE_VALID(sc, id);
    }
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    bool anyFire = false;
    for (const auto& id: stuck)
    {
        anyFire = anyFire || !firesSinceRelease(sc, id).empty();
    }
    if (!anyFire)
    {
        std::string frames;
        for (const auto& id: stuck)
        {
            sc.heal(id);
            frames += " " + serverFramesText(sc, id, silenceStart(sc, id));
        }
        if (auto* r = sc.relayIf())
        {
            r->resume();
        }
        return sc.report(Outcome::Red, "signature=NO_FIRE_TARGET_BLOCKED" + frames);
    }
    // The turn releases (L1 reason=turn) and the next files' admissions.
    const auto turnRelease = [&sc](const std::string& id)
    {
        return l1Line(sc, "release", sc.file(id).urlh, sc.releasedAt(), "reason=turn");
    };
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&]()
        {
            for (const auto& [id, n]: next)
            {
                if (!turnRelease(id) || !sc.finished(n))
                {
                    return false;
                }
            }
            return true;
        },
        zwTurnBudgetMs(stuckHooked) + (stuckHooked ? 240000 : 120000));
    bool green = true;
    bool slotHeld = false;
    std::string detail = std::string("stuckHooked=") + (stuckHooked ? "1" : "0") +
                         " waitMs=" + std::to_string(msSince(t0)) + " ";
    for (const auto& id: stuck)
    {
        const RoleFile f = sc.file(id);
        const auto fires = firesSinceRelease(sc, id);
        const auto rel = turnRelease(id);
        slotHeld = slotHeld || !rel;
        // Validity: an L2 on the target before its turn release.
        bool l2Before = false;
        for (const auto& l: sc.echo().lines(kL2Marker, sc.releasedAt()))
        {
            l2Before =
                l2Before || (lineField(l.text, "urlh") == f.urlh && (!rel || l.when < rel->when));
        }
        if (rel && !l2Before)
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                            id + " gave its turn away before any L2 (" + rel->text +
                                                ")");
            return false;
        }
        unsigned l4 = 0;
        unsigned l4at30 = 0;
        for (const auto& l: sc.echo().lines(kL4Marker, sc.releasedAt()))
        {
            if (lineField(l.text, "urlh") == f.urlh)
            {
                ++l4;
                l4at30 += lineFieldInt(l.text, "ageS").value_or(0) == 30 ? 1u : 0u;
            }
        }
        bool notHonoured = false;
        if (!fires.empty())
        {
            notHonoured =
                !checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true)
                     .honoured;
        }
        const auto l7 = l7Lines(sc, f.urlh, sc.releasedAt(), Clock::now());
        const bool sendStuck = rel && rel->text.find("sendStuck=1") != std::string::npos;
        const bool byTurnLimit = rel && lineFieldInt(rel->text, "noCreditS").has_value();
        // Not re-admitted while it stays blocked.
        const auto readmitted = rel ? l1Line(sc, "admit", f.urlh, rel->when) : std::nullopt;
        const bool ok = !fires.empty() && notHonoured && l4 >= 1 && l4at30 >= 1 && l7.empty() &&
                        rel && sendStuck && !readmitted && !sc.finished(id);
        green = green && ok;
        detail += id + "{fires=" + std::to_string(fires.size()) +
                  " notHonoured=" + (notHonoured ? "1" : "0") + " L4=" + std::to_string(l4) +
                  " L4@30=" + std::to_string(l4at30) + " L7=" + std::to_string(l7.size()) +
                  " turn=" +
                  (rel ? (sendStuck   ? "sendStuck" :
                          byTurnLimit ? "turnLimit" :
                                        "other") :
                         "none") +
                  " fireToTurnMs=" +
                  (rel && !fires.empty() ? std::to_string(msBetween(fires.front().t, rel->when)) :
                                           std::string("-")) +
                  " readmittedWhileBlocked=" + (readmitted ? "1" : "0") + "} ";
    }
    // Residual (recorded): the stuck set and the engine's open-connection high-water mark.
    if (const auto last = sc.e1().last())
    {
        detail += "residual{stuck=" + std::to_string(stuck.size()) +
                  " hwmOpenConnsTotal=" + std::to_string(last->s.hwm.hwmOpenConnsTotal) +
                  " hwmPinnedSending=" + std::to_string(last->s.hwm.hwmPinnedSending) + "} ";
    }
    // Heal: every stuck target's fire is void once its send returns; it is admitted again and
    // completes.
    const auto healedAt = Clock::now();
    for (const auto& id: stuck)
    {
        sc.heal(id);
    }
    if (auto* r = sc.relayIf())
    {
        r->resume();
    }
    detail += cancelHelpers(sc, helperIds(sc, stuck)) + " ";
    const bool done = waitAllFinished(sc, 150000);
    for (const auto& id: stuck)
    {
        const RoleFile f = sc.file(id);
        const auto fires = firesSinceRelease(sc, id);
        const bool voided =
            !fires.empty() &&
            voidLinesOf(sc.echo(), fires.front().conn, healedAt - Ms(100), Clock::now()) > 0;
        const HealResume h = healResume(sc, id, healedAt, /*readmit=*/true);
        green = green && voided && h.ok();
        detail += id + "AfterHeal{void=" + (voided ? "1" : "0") + " " + h.text() + "} ";
    }
    // MQ and the heads per class over the whole cell, the heal included (C1-C8).
    std::vector<std::pair<std::string, std::string>> passes(next.begin(), next.end());
    SlotPassOpts opts;
    opts.heldReasons = {"turn"};
    opts.stuck = stuck;
    opts.stuckWindowMs = zwStuckWindowMs(stuckHooked);
    opts.expectedStuckYields = static_cast<int>(stuck.size());
    std::string why;
    green = slotPasses(passes, opts)(sc, why) && green;
    detail += why;
    const auto mo = sc.verify({}, /*requireAll=*/green && done);
    detail += "MO=" + mo.str();
    if (slotHeld)
    {
        return sc.report(Outcome::Red, "signature=SLOT_HELD " + detail);
    }
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// Row 39 (SPinZwPileupWin) and its seam twin (SPinZwPileup_Seam, row 39b): N restored files of one
// class, each blocked inside its send (Windows: STALL_UP; seam: BLOCK-U) once its own pool has a
// rate. A holder stuck in its send gives the turn away once it had no progress for the send-stuck
// window (hooked 60 s), so the pile-up grows by at most one stuck pool per window:
// S(t) <= min(N, 1 + floor((t - t1) / min(W_stuck, W_MAX))); the last holder keeps the slot (no
// admissible waiter is left). Judged after 300 s and the heal:
//  - row 39: S at each admission and in each E1 sample <= the formula, blocked connections (inside
//    a send for >= 1 s) <= C x S(t) (PILEUP_ABOVE_FORMULA); hwmOpenConnsTotal <= C x (2 + max|H|):
//    one admitted or completing pool beside the held ones (OPEN_OVER_CAP); 0 L7; every turn given
//    away with sendStuck=1; each yield passes the slot <= 5 s later (MQ);
//  - the heads per class over the whole cell (C1-C8: held reason turn, N - 1 sendStuck yields);
//  - C9: every holder's send returns (void); the yielded ones are admitted again in their yield
//    order, each <= 5 s after the later of its void and its class becoming free; all complete; MO.
// Validity: every admitted holder armed and engaged (CELLSB_REQUIRE_VALID), >= 1 L4 (else
// NOT_ENGAGED). RED signature: SLOT_HELD (no turn given away within 300 s).
bool runPileupCell(StallScenario& sc, const std::vector<std::string>& ids, const bool stuckHooked)
{
    (void)sc.waitFor(
        []()
        {
            return false;
        },
        300000);
    const long long turnMs = zwStuckWindowMs(stuckHooked);
    const long long cycle = std::min(turnMs, kWMaxMs);
    const auto n = static_cast<unsigned>(ids.size());
    const auto conns = static_cast<unsigned>(sc.spec().conns);
    std::string detail = std::string("stuckHooked=") + (stuckHooked ? "1" : "0") + " ";
    std::optional<Clock::time_point> t1;
    unsigned l7Total = 0;
    unsigned turns = 0;
    unsigned turnsNotStuck = 0; // a turn given away without sendStuck=1: not the yield under test
    std::vector<Clock::time_point> stuckSince;
    std::vector<std::pair<Clock::time_point, std::string>> yields;
    std::set<std::string> urlhs;
    for (const auto& id: ids)
    {
        const RoleFile f = sc.file(id);
        urlhs.insert(f.urlh);
        const auto adm = admittedAt(sc, id);
        if (adm)
        {
            CELLSB_REQUIRE_VALID(sc, id);
        }
        const auto fires = firesSinceRelease(sc, id);
        long long wMs = -1;
        if (!fires.empty())
        {
            wMs = checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true)
                      .wMs;
        }
        l7Total += static_cast<unsigned>(l7Lines(sc, f.urlh, sc.releasedAt(), Clock::now()).size());
        const auto rel = l1Line(sc, "release", f.urlh, sc.releasedAt(), "reason=turn");
        const bool sendStuck = rel && rel->text.find("sendStuck=1") != std::string::npos;
        turns += rel ? 1u : 0u;
        turnsNotStuck += rel && !sendStuck ? 1u : 0u;
        if (sendStuck)
        {
            yields.emplace_back(rel->when, id);
        }
        if (adm)
        {
            stuckSince.push_back(*adm);
            if (!t1 || *adm < *t1)
            {
                t1 = adm;
            }
        }
        detail += id + "{admitMs=" +
                  (adm ? std::to_string(msBetween(sc.releasedAt(), *adm)) : std::string("-")) +
                  " fires=" + std::to_string(fires.size()) + " w=" + std::to_string(wMs) +
                  " turnMs=" +
                  (rel && adm ? std::to_string(msBetween(*adm, rel->when)) : std::string("-")) +
                  (sendStuck ? " sendStuck" : "") + "} ";
    }
    const auto l4Total = static_cast<unsigned>(sc.lines(kL4Marker));
    // Row 39 per E1 sample: stuck pools and their blocked connections against S(t).
    bool aboveFormula = false;
    std::string aboveWhy;
    unsigned maxStuck = 0;
    unsigned maxBlocked = 0;
    for (const auto& smp: sc.e1().samples())
    {
        if (!t1 || smp.t < *t1)
        {
            continue;
        }
        unsigned stuckPools = 0;
        unsigned blocked = 0;
        for (const auto& p: smp.s.pools)
        {
            if (!p.pinned || !urlhs.count(p.urlh))
            {
                continue;
            }
            unsigned b = 0;
            for (const auto& c: p.conns)
            {
                b += c.sendEnteredAgeDs >= 10 ? 1u : 0u;
            }
            blocked += b;
            stuckPools += b ? 1u : 0u;
        }
        maxStuck = std::max(maxStuck, stuckPools);
        maxBlocked = std::max(maxBlocked, blocked);
        const auto bound = static_cast<unsigned>(
            std::min<long long>(n, 1 + (msBetween(*t1, smp.t) + kManagerPassMs) / cycle));
        if ((stuckPools > bound || blocked > conns * bound) && aboveWhy.empty())
        {
            aboveFormula = true;
            aboveWhy = " firstAbove{tMs=" + std::to_string(msBetween(sc.releasedAt(), smp.t)) +
                       " stuck=" + std::to_string(stuckPools) +
                       " blocked=" + std::to_string(blocked) + " S=" + std::to_string(bound) + "}";
        }
    }
    // ... and at each admission (the held pools then).
    for (std::size_t i = 0; t1 && i < stuckSince.size(); ++i)
    {
        unsigned stuckNow = 0;
        for (const auto& t: stuckSince)
        {
            stuckNow += t <= stuckSince[i] ? 1u : 0u;
        }
        const long long bound =
            std::min<long long>(n, 1 + (msBetween(*t1, stuckSince[i]) + kManagerPassMs) / cycle);
        aboveFormula = aboveFormula || static_cast<long long>(stuckNow) > bound;
    }
    // MQ per yield: the next admission in the class <= 5 s after it.
    bool mqOk = true;
    const auto l1 = l1Lines(sc.echo(), sc.releasedAt());
    for (const auto& y: yields)
    {
        const auto at = y.first;
        const int cls = sc.file(y.second).cls;
        const bool passed = std::any_of(l1.begin(),
                                        l1.end(),
                                        [at, cls](const L1Line& x)
                                        {
                                            return x.verb == "admit" && x.cls == cls && x.t >= at &&
                                                   msBetween(at, x.t) <= 5000 + 200;
                                        });
        mqOk = mqOk && passed;
    }
    // hwmOpenConnsTotal against row 39: C x (2 + max|H|).
    unsigned maxHeld = 0;
    (void)maxHeldPerClass(heldSpans(l1, {"turn"}), maxHeld);
    const auto last = sc.e1().last();
    const unsigned hwmOpen = last ? last->s.hwm.hwmOpenConnsTotal : 0u;
    const unsigned openBound = conns * (2 + maxHeld);
    const bool openOk = hwmOpen <= openBound;
    detail +=
        "L4=" + std::to_string(l4Total) + " L7=" + std::to_string(l7Total) +
        " turns=" + std::to_string(turns) + " turnsNotSendStuck=" + std::to_string(turnsNotStuck) +
        " maxStuck=" + std::to_string(maxStuck) + " maxBlockedConns=" + std::to_string(maxBlocked) +
        (aboveFormula ? " signature=PILEUP_ABOVE_FORMULA" + aboveWhy : "") + " " +
        (openOk ? "" : "signature=OPEN_OVER_CAP ") +
        "hwmOpenConnsTotal=" + std::to_string(hwmOpen) + "<=" + std::to_string(openBound) +
        " MQ(yields)=" + (mqOk ? "ok" : "FAIL") + " ";
    // Heal (C9).
    const auto healedAt = Clock::now();
    for (const auto& id: ids)
    {
        sc.heal(id);
    }
    if (auto* r = sc.relayIf())
    {
        r->resume();
    }
    if (l4Total == 0)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged, "pile-up without L4: " + detail);
        return false;
    }
    if (turns == 0)
    {
        (void)waitAllFinished(sc, 150000);
        return sc.report(Outcome::Red, "signature=SLOT_HELD " + detail);
    }
    const bool done = waitAllFinished(sc, 150000);
    bool healOk = true;
    std::vector<std::pair<Clock::time_point, std::string>> readmits;
    for (const auto& id: ids)
    {
        const bool yielded = std::any_of(yields.begin(),
                                         yields.end(),
                                         [&id](const auto& y)
                                         {
                                             return y.second == id;
                                         });
        const HealResume h = healResume(sc, id, healedAt, yielded);
        healOk = healOk && h.ok();
        if (h.readmitAt)
        {
            readmits.emplace_back(*h.readmitAt, id);
        }
        detail += id + "AfterHeal{" + h.text() + "} ";
    }
    std::sort(yields.begin(), yields.end());
    std::sort(readmits.begin(), readmits.end());
    bool inYieldOrder = readmits.size() == yields.size();
    for (std::size_t i = 0; inYieldOrder && i < yields.size(); ++i)
    {
        inYieldOrder = readmits[i].second == yields[i].second;
    }
    detail += std::string("readmittedInYieldOrder=") + (inYieldOrder ? "1" : "0") + " ";
    SlotPassOpts opts;
    opts.heldReasons = {"turn"};
    opts.stuck = ids;
    opts.stuckWindowMs = turnMs;
    opts.expectedStuckYields = static_cast<int>(n) - 1;
    const auto heads = checkHeads(headsSpecOf(sc, opts), sc.e1(), sc.echo(), sc.releasedAt());
    detail += std::string("heads=") + (heads.ok ? "ok" : "FAIL") + "(" + heads.detail + ") ";
    const bool green = !aboveFormula && openOk && l7Total == 0 && turnsNotStuck == 0 && mqOk &&
                       heads.ok && done && healOk && inYieldOrder;
    const auto mo = sc.verify({}, /*requireAll=*/green);
    detail += "MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// S-int (seam twin): holds healed on the fire, re-armed at the next credit, `holds` times.
// ≥ 1 fire per hold, ≤ 2 episodes per hold, 0 invalidations, completes resumed, MO. RED
// signature: a hold that engaged the seam got no fire.
bool runIntermittentSeamCell(StallScenario& sc, const int holds)
{
    const RoleFile a = sc.file("A");
    std::string detail;
    bool green = true;
    for (int h = 0; h < holds; ++h)
    {
        const auto holdStart = Clock::now();
        if (h > 0)
        {
            sc.arm(capSilence("A", kCap4M, true, ArmAt::Manual));
        }
        const auto firedInHold = [&sc, holdStart]()
        {
            for (const auto& f: sc.firesOn("A"))
            {
                if (f.t >= holdStart)
                {
                    return true;
                }
            }
            return false;
        };
        // The hold's window runs from its arm (hold 0: once the pool-rate gate is met), or from
        // A's last server frame or accepted write after it (quietSince).
        const AnchorFn fromArm = [&sc, holdStart](const std::string& id)
        {
            return sc.armedAt(id).value_or(holdStart);
        };
        (void)waitQuietShifted(
            sc,
            {"A"},
            fromArm,
            [&]()
            {
                const auto armed = sc.armedAt("A");
                const bool expired =
                    armed && quietFor(sc, "A", *armed, neverWindowOf(sc, "A") + 30000);
                return firedInHold() || sc.finished("A") || sc.gateFailed("A") || expired;
            },
            [&sc, h]()
            {
                return neverWindowOf(sc, "A") + 30000 + (h == 0 ? kPoolRateGateTimeoutMs : 0);
            });
        const std::string frames = serverFramesText(sc, "A", fromArm("A"));
        const bool fired = firedInHold();
        if (h == 0)
        {
            CELLSB_REQUIRE_VALID(sc, "A");
            CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
        }
        if (sc.finished("A"))
        {
            detail += "hold" + std::to_string(h) + "{finishedBeforeFire} ";
            green = false;
            break;
        }
        if (!fired || !sc.seamEngaged("A"))
        {
            sc.heal("A");
            if (!sc.seamEngaged("A"))
            {
                sc.cleanup();
                ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                                "hold " + std::to_string(h) + " did not engage");
                return false;
            }
            if (h == 0)
            {
                return sc.report(Outcome::Red, "signature=NO_FIRE_IN_HOLD hold=0 " + frames);
            }
            detail += "hold" + std::to_string(h) + "{nofire " + frames + "} ";
            green = false;
            break;
        }
        // The fire healed the seam; wait for the next credit before re-arming.
        const auto healedAt = Clock::now();
        (void)sc.waitFor(
            [&]()
            {
                return sc.events().lastCredit(a.fileno).value_or(Clock::time_point{}) > healedAt ||
                       sc.finished("A");
            },
            30000);
        long long maxEpisode = 0;
        long long resetCse = -1;
        for (const auto& l: sc.echo().lines(kL2Marker, holdStart))
        {
            if (lineField(l.text, "urlh") != a.urlh)
            {
                continue;
            }
            maxEpisode =
                std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
            if (resetCse < 0)
            {
                resetCse = lineFieldInt(l.text, "confirmedSinceEpisode").value_or(-1);
            }
        }
        unsigned holdFires = 0;
        for (const auto& f: sc.firesOn("A"))
        {
            holdFires += f.t >= holdStart ? 1u : 0u;
        }
        green = green && maxEpisode <= 2;
        detail += "hold" + std::to_string(h) + "{fires=" + std::to_string(holdFires) +
                  " maxEpisode=" + std::to_string(maxEpisode) + " cse=" + std::to_string(resetCse) +
                  " " + frames + "} ";
    }
    sc.heal("A");
    const auto inv = sc.events().invalidationsOf(a.urlh);
    green = green && inv.empty();
    green = sc.waitFor(
                [&sc]()
                {
                    return sc.finished("A");
                },
                180000) &&
            sc.completed("A") && green;
    detail += "invalidations=" + std::to_string(inv.size());
    const auto mo = sc.verify({}, green);
    detail += " MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// Relay positive control on a single-file class pool: the mode engages and the existing
// (engine-gate) watchdog recovers it. FORWARD: the upload completes through the relay.
bool runRelayControl(StallScenario& sc,
                     ::sdk_test::SilentRelay& relay,
                     const ::sdk_test::RelayMode mode)
{
    // 256 MiB F under CPU stress moves at ~1.2 MB/s (~230 s total): 2x+ margin for loaded runs.
    constexpr long long kRelayControlCompletionMs = 600000;
    if (mode == ::sdk_test::RelayMode::Forward)
    {
        const bool done = sc.waitFor(
            [&sc]()
            {
                return sc.finished("F");
            },
            kRelayControlCompletionMs);
        std::size_t storageTunnels = 0;
        for (const auto& t: relay.connectTargets())
        {
            storageTunnels += t.find("userstorage") != std::string::npos ? 1u : 0u;
        }
        if (storageTunnels == 0)
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                            "no storage tunnel through the relay");
            return false;
        }
        const bool green = done && sc.completed("F");
        const auto mo = sc.verify({}, green);
        return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther,
                         "storageTunnels=" + std::to_string(storageTunnels) + " MO=" + mo.str());
    }
    waitFiresOrNever(sc, {"F"}, 120000);
    CELLSB_REQUIRE_VALID(sc, "F");
    const auto fires = sc.firesOn("F");
    if (fires.empty())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        std::string("the existing watchdog did not fire under ") +
                                            ::sdk_test::toString(mode) + " " +
                                            serverFramesText(sc, "F", silenceStart(sc, "F")));
        return false;
    }
    auto fc = checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), false);
#ifdef _WIN32
    if (mode == ::sdk_test::RelayMode::StallUp)
    {
        // Schannel: the blocked send cannot honour the fire until the peer reads again.
        const bool blocked = !fc.honoured;
        relay.resume();
        (void)sc.waitFor(
            [&sc]()
            {
                return sc.finished("F");
            },
            kRelayControlCompletionMs);
        const bool green = blocked && sc.completed("F");
        const auto mo = sc.verify({}, green);
        return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther,
                         std::string("blockedSend=") + (blocked ? "1" : "0") + " " +
                             fireCheckText(fc) + " MO=" + mo.str());
    }
#endif
    bool green = sc.waitFor(
                     [&sc]()
                     {
                         return sc.finished("F");
                     },
                     kRelayControlCompletionMs) &&
                 sc.completed("F");
    TargetEval t = evalTarget(sc, "F", false);
    green = targetGreen(t) && green;
    const auto mo = sc.verify({}, green);
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther,
                     evalText(t) + " " + serverFramesText(sc, "F", silenceStart(sc, "F")) +
                         " MO=" + mo.str());
}

// ---------------------------------------------------------------------------------------------
// Extended cells: helpers
// ---------------------------------------------------------------------------------------------

std::string hostOf(const std::string& url)
{
    return urlHost(url);
}

// Another pool of the run (class or other pinned URL) on the target's host: a host-scoped
// relay arm would silence it too (INVALID_SAME_HOST).
std::optional<std::string> sameHostReason(StallScenario& sc, const std::string& id)
{
    const RoleFile t = sc.file(id);
    const std::string host = hostOf(t.url);
    for (const auto& f: sc.files())
    {
        if (f.role.id != id && !f.url.empty() && hostOf(f.url) == host)
        {
            return "role " + f.role.id + " shares host " + host;
        }
    }
    if (const auto last = sc.e1().last())
    {
        for (const auto& p: last->s.pools)
        {
            if (!p.pinned && !p.retiring && hostOf(p.url) == host)
            {
                return "class pool " + p.urlh + " shares host " + host;
            }
        }
    }
    return std::nullopt;
}

#define CELLSB_REQUIRE_DISTINCT_HOST(SC, ID) \
    do \
    { \
        if (const auto why = sameHostReason((SC), (ID))) \
        { \
            (SC).cleanup(); \
            ADD_FAILURE() << invalidMessage(InvalidCode::SameHost, *why); \
            return false; \
        } \
    } \
    while (0)

// "[WsRefresh] ... reason=handshakefail pinned=1" lines (FX-M4a: none for a pinned pool).
std::size_t pinnedHandshakeFailRefreshes(StallScenario& sc)
{
    std::size_t n = 0;
    for (const auto& l: sc.echo().lines("[WsRefresh]", sc.releasedAt()))
    {
        n += (l.text.find("reason=handshakefail") != std::string::npos &&
              l.text.find("pinned=1") != std::string::npos) ?
                 1u :
                 0u;
    }
    return n;
}

// Handshake-level pinned invalidation: one invalidation of A with reason "handshake",
// 0 L2 on A (SPinHs) or MF first (SPinFail), MQ, no pinned handshakefail refresh, RO.
bool runHandshakeInvalidationCell(StallScenario& sc, const bool expectFireFirst)
{
    const RoleFile a = sc.file("A");
    const std::string host = hostOf(a.url);
    auto* relay = sc.relayIf();
    bool refused = false;
    const bool invalidated = sc.waitFor(
        [&]()
        {
            if (expectFireFirst && !refused && !sc.firesOn("A").empty())
            {
                // Silent, then the relay refuses every new CONNECT to A's host.
                relay->refuseConnect(host, true);
                refused = true;
            }
            const bool inv = !sc.events().invalidationsOf(a.urlh).empty();
            if (inv)
            {
                relay->disarmHost(host);
                relay->refuseConnect(host, false);
            }
            return inv;
        },
        expectFireFirst ? 190000 : 290000);
    CELLSB_REQUIRE_DISTINCT_HOST(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    relay->disarmHost(host);
    relay->refuseConnect(host, false);
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const auto fires = sc.firesOn("A");
    std::string detail = "fires=" + std::to_string(fires.size()) +
                         " invalidations=" + std::to_string(inv.size()) +
                         " reason=" + (inv.empty() ? std::string("-") : inv.front().reason) +
                         " handshakes=" + std::to_string(sc.events().handshakesTo(a.url));
    if (expectFireFirst && fires.empty())
    {
        return sc.report(Outcome::Red, "signature=NO_FIRE_ON_TARGET " + detail);
    }
    if (!invalidated)
    {
        return sc.report(Outcome::Red, "signature=NO_F6_INVALIDATION " + detail);
    }
    bool green = inv.size() == 1 && inv.front().reason == "handshake";
    if (expectFireFirst)
    {
        const auto fc =
            checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
        green = green && fc.windowOk && fc.honoured;
        detail += " MF=" + fireCheckText(fc);
    }
    else
    {
        green = green && fires.empty();
    }
    const std::size_t hsRefresh = pinnedHandshakeFailRefreshes(sc);
    green = green && hsRefresh == 0;
    detail += " pinnedHandshakefailRefreshes=" + std::to_string(hsRefresh);
    green = waitAllFinished(sc, 150000) && green;
    const auto afterAt = sc.recordRestart("A");
    green = green && afterAt.has_value();
    std::string why;
    green = slotPasses({{"A", "B"}})(sc, why) && green;
    detail += " " + why;
    const auto mo = sc.verify({"A"}, green, {{"A", inv.front().t}});
    detail += " MO+RO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// S-pin-pause: pause A 2 s before its predicted fire for 3 w, then resume. At the pause the slot
// is released and W1 admitted <= 5 s; fires on paused A <= C; no episode added; A re-admitted
// only when the class slot frees; then MP, MO.
bool runPauseCell(StallScenario& sc, const int conns)
{
    const RoleFile a = sc.file("A");
    const long long w = ackStallW0Ms();
    // Predicted fire: every OPEN connection of A inbound- and send-quiet for w.
    std::optional<Clock::time_point> pausedAt;
    (void)sc.waitFor(
        [&]()
        {
            const auto last = sc.e1().last();
            if (!last || !sc.seamEngaged("A"))
            {
                return false;
            }
            const auto* p = poolOfUrlh(last->s, a.urlh, true);
            if (!p || !p->openConns)
            {
                return false;
            }
            dstime minAge = -1;
            for (const auto& c: p->conns)
            {
                if (c.readyState != 1)
                {
                    continue;
                }
                const dstime age = std::min<dstime>(c.lastInboundAgeDs, c.lastSendAgeDs);
                minAge = minAge < 0 ? age : std::min<dstime>(minAge, age);
            }
            return minAge >= 0 && static_cast<long long>(minAge) * 100 >= w - 2000;
        },
        90000);
    if (!sc.firesOn("A").empty() || !sc.seamEngaged("A"))
    {
        // Fired before the pause point, or never stalled.
        CELLSB_REQUIRE_VALID(sc, "A");
    }
    pausedAt = Clock::now();
    if (!pauseByTag(sc.api(), a.tag, true))
    {
        ADD_FAILURE() << "pause of A failed";
        return false;
    }
    std::this_thread::sleep_for(Ms(3 * w));
    const unsigned firesWhilePaused = static_cast<unsigned>(sc.firesOn("A").size());
    if (!pauseByTag(sc.api(), a.tag, false))
    {
        ADD_FAILURE() << "resume of A failed";
        return false;
    }
    const auto resumedAt = Clock::now();
    waitFiresOrNever(sc, {"A"}, 120000);
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    const auto fires = sc.firesOn("A");
    std::string detail = "firesWhilePaused=" + std::to_string(firesWhilePaused) +
                         " fires=" + std::to_string(fires.size()) + " " +
                         serverFramesText(sc, "A", resumedAt);
    if (fires.empty())
    {
        return sc.report(Outcome::Red, "signature=NO_FIRE_ON_TARGET " + detail);
    }
    bool green = firesWhilePaused <= static_cast<unsigned>(conns);
    // The released slot at the pause, W1 admitted <= 5 s.
    std::optional<Clock::time_point> pauseRelease;
    for (const auto& r: sc.events().releases())
    {
        if (r.key == a.urlh && r.reason == "pause" && r.t >= *pausedAt)
        {
            pauseRelease = r.t;
            break;
        }
    }
    const auto w1Admit = admittedAt(sc, "W1");
    green = green && pauseRelease && w1Admit && msBetween(*pauseRelease, *w1Admit) <= 5200;
    long long maxEpisode = 0;
    for (const auto& l: sc.echo().lines(kL2Marker, sc.releasedAt()))
    {
        if (lineField(l.text, "urlh") == a.urlh)
        {
            maxEpisode =
                std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
        }
    }
    green = green && maxEpisode <= 1;
    detail += " pauseRelease=" + std::string(pauseRelease ? "yes" : "no") + " W1admitAfterMs=" +
              (pauseRelease && w1Admit ? std::to_string(msBetween(*pauseRelease, *w1Admit)) : "-") +
              " maxEpisode=" + std::to_string(maxEpisode) +
              " resumeToFireMs=" + std::to_string(msBetween(resumedAt, fires.back().t));
    // MP after the post-resume fire.
    Fire last = fires.back();
    const auto mp = checkProgress(last,
                                  last,
                                  a.tag,
                                  a.name,
                                  a.url,
                                  sc.e1(),
                                  sc.events(),
                                  sc.recorder(),
                                  a.urlh,
                                  a.fileno);
    green = green && mp.ok;
    detail += " MP=" + mp.detail;
    green = waitAllFinished(sc, 150000) && green;
    if (const auto e = sc.e1().last())
    {
        green = green && e->s.hwm.hwmAdmittedPerClass <= 1;
        detail += " hwmAdmittedPerClass=" + std::to_string(e->s.hwm.hwmAdmittedPerClass);
    }
    const auto mo = sc.verify({}, green);
    detail += " MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// Drops the first completion frame of one fileno (S-pin-tail).
class DropFirstCompletion
{
public:
    explicit DropFirstCompletion(const std::uint32_t fileno):
        mState(std::make_shared<State>())
    {
        mState->fileno = fileno;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadDropCompletion = [st = mState](std::uint32_t f)
        {
            if (f == st->fileno && !st->dropped.exchange(true))
            {
                st->at = Clock::now().time_since_epoch().count();
                return true;
            }
            return false;
        };
    }

    ~DropFirstCompletion()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
    }

    DropFirstCompletion(const DropFirstCompletion&) = delete;
    DropFirstCompletion& operator=(const DropFirstCompletion&) = delete;

    bool dropped() const
    {
        return mState->dropped.load();
    }

    Clock::time_point at() const
    {
        return Clock::time_point(Clock::duration(mState->at.load()));
    }

private:
    struct State
    {
        std::uint32_t fileno = 0;
        std::atomic<bool> dropped{false};
        std::atomic<Clock::rep> at{0};
    };

    std::shared_ptr<State> mState;
};

class ScopedTailCompletionWindow
{
public:
    explicit ScopedTailCompletionWindow(const dstime ds)
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [ds](dstime& v)
        {
            v = ds;
        };
    }

    ~ScopedTailCompletionWindow()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
    }

    ScopedTailCompletionWindow(const ScopedTailCompletionWindow&) = delete;
    ScopedTailCompletionWindow& operator=(const ScopedTailCompletionWindow&) = delete;
};

// The MAC fold engages past 97.5 MiB of a file.
constexpr long long kFoldBytes = 97 * static_cast<long long>(kMiB) + 512 * 1024;

// SInt_Ci staging (A-r67c): A's rate during the resumes (the holds run uncapped: a capped hold got
// no fire, sim run 1), so the file outlasts every registered hold with half of it left: half the
// file over holds x resumeMs (CI 512 MiB, 8 x 20 s: 1677721 B/s; long 11 x 60 s: 406720 B/s). No
// credit reaches A while it is held, so only the resumes consume the file.
long long sintResumeCapBps(const std::size_t fileBytes, const int holds, const long long resumeMs)
{
    return static_cast<long long>(
        fileBytes / 2 * 1000 /
        (static_cast<std::size_t>(holds) * static_cast<std::size_t>(resumeMs)));
}

// S-int on the relay: `holds` holds, each of max(holdMs, w + 5 s) with w the window the build
// publishes for A's pool (the resume rate enlarges it), uncapped, and resumes of resumeMs at
// resumeCapBps. A hold ends at that length once it fired (else when A has been quiet for w + 5 s,
// 2 x the length at most; w re-read at every poll). Per hold on a2: >= 1 fire, <= 2 episodes, and
// from the second hold on its first L2 at episode=1 (the resume's credit reset the episode). Then
// the cap is lifted: 0 invalidations, completes, the MAC fold engaged (A confirmed > 97.5 MiB), MO.
// Fewer holds than registered (A finished first) is INVALID_STAGING. RED signature (a0/a1):
// NO_FIRE_IN_HOLD on hold 0.
bool runIntermittentRelayCell(StallScenario& sc,
                              const int holds,
                              const long long holdMs,
                              const long long resumeMs,
                              const long long resumeCapBps)
{
    const RoleFile a = sc.file("A");
    auto* targeting = sc.targeting();
    auto* relay = sc.relayIf();
    std::string detail = "resumeCapBps=" + std::to_string(resumeCapBps) + " ";
    bool green = true;
    // Hold 0 is armed by the scenario (FirstCredit); later holds are armed here.
    (void)sc.waitFor(
        [&sc]()
        {
            return sc.armedAt("A").has_value();
        },
        60000);
    int holdsDone = 0;
    for (int h = 0; h < holds && !sc.finished("A"); ++h)
    {
        const auto holdStart = Clock::now();
        if (h > 0)
        {
            sc.api().setMaxUploadSpeed(-1);
            sc.arm(relaySilence("A", holdBothGreenArm(), false, ArmAt::Manual));
        }
        const auto windowMs = [&sc]()
        {
            return episodeWindowOf(sc, "A", ackStallW0Ms());
        };
        long long len = std::max<long long>(holdMs, windowMs() + 5000);
        // The hold lasts len; until its first fire it also lasts until A's last server frame or
        // accepted write in it (quietSince) is w + 5 s old, since that fire is due w after that
        // stamp, not after the arm (2 len at most). Once it fired, the reconnected connection's
        // writes into the absorbing relay restart the quiet clock at every fire, so a hold that
        // kept waiting for quiet would run to its cap and reach 3 episodes by construction.
        const auto firedInHold = [&sc, holdStart]()
        {
            const auto fires = sc.firesOn("A");
            return std::any_of(fires.begin(),
                               fires.end(),
                               [holdStart](const Fire& f)
                               {
                                   return f.t >= holdStart;
                               });
        };
        for (;;)
        {
            len = std::max<long long>(holdMs, windowMs() + 5000);
            if ((msSince(holdStart) >= len &&
                 (firedInHold() || quietFor(sc, "A", holdStart, windowMs() + 5000))) ||
                msSince(holdStart) >= 2 * len)
            {
                break;
            }
            std::this_thread::sleep_for(Ms(200));
        }
        const std::string frames = serverFramesText(sc, "A", holdStart);
        unsigned holdFires = 0;
        for (const auto& f: sc.firesOn("A"))
        {
            holdFires += f.t >= holdStart ? 1u : 0u;
        }
        if (h == 0)
        {
            CELLSB_REQUIRE_VALID(sc, "A");
            CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
        }
        targeting->deactivate(a.url);
        relay->resume();
        sc.api().setMaxUploadSpeed(resumeCapBps);
        ++holdsDone;
        if (holdFires == 0)
        {
            if (h == 0)
            {
                return sc.report(Outcome::Red, "signature=NO_FIRE_IN_HOLD hold=0 " + frames);
            }
            green = false;
        }
        long long maxEpisode = 0;
        long long firstEpisode = -1;
        for (const auto& l: sc.echo().lines(kL2Marker, holdStart))
        {
            if (lineField(l.text, "urlh") == a.urlh)
            {
                const long long ep = lineFieldInt(l.text, "episode").value_or(0);
                firstEpisode = firstEpisode < 0 ? ep : firstEpisode;
                maxEpisode = std::max<long long>(maxEpisode, ep);
            }
        }
        // The resume before this hold delivered credit: its first fire starts episode 1 again.
        const bool reset = h == 0 || firstEpisode == 1;
        green = green && maxEpisode <= 2 && reset;
        detail += "hold" + std::to_string(h) + "{lenMs=" + std::to_string(len) +
                  " fires=" + std::to_string(holdFires) +
                  " firstEpisode=" + std::to_string(firstEpisode) +
                  " maxEpisode=" + std::to_string(maxEpisode) +
                  (reset ? "" : " signature=NO_EPISODE_RESET") + " " + frames + "} ";
        std::this_thread::sleep_for(Ms(resumeMs));
    }
    // Staging validity: every registered hold ran (A did not finish first).
    if (holdsDone < holds)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "A finished after " + std::to_string(holdsDone) + " of " +
                                            std::to_string(holds) + " holds: " + detail);
        return false;
    }
    sc.api().setMaxUploadSpeed(-1);
    detail += "capLifted ";
    const auto inv = sc.events().invalidationsOf(a.urlh);
    green = green && inv.empty();
    long long maxConfirmed = 0;
    green = sc.waitFor(
                [&sc, &a, &maxConfirmed]()
                {
                    if (const auto last = sc.e1().last())
                    {
                        if (const auto* f = findFileByTag(last->s, a.tag))
                        {
                            maxConfirmed = std::max<long long>(maxConfirmed, f->confirmed);
                        }
                    }
                    return sc.finished("A");
                },
                600000) &&
            sc.completed("A") && green;
    for (const auto& smp: sc.e1().samples())
    {
        if (const auto* f = findFileByTag(smp.s, a.tag))
        {
            maxConfirmed = std::max<long long>(maxConfirmed, f->confirmed);
        }
    }
    const bool foldEngaged = maxConfirmed > kFoldBytes;
    green = green && foldEngaged;
    detail += "invalidations=" + std::to_string(inv.size()) +
              " maxConfirmed=" + std::to_string(maxConfirmed) +
              " foldEngaged=" + (foldEngaged ? "1" : "0");
    const auto mo = sc.verify({}, green);
    detail += " MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// S-int-noprog (seam): swallowed holds with 3 s unswallowed windows in between; the resends in
// those windows are duplicates (no credit), so the episodes reach 3 and A is invalidated and
// restarted from 0 (RO).
bool runNoProgressCell(StallScenario& sc)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::size_t seenFires = 0;
    // The cap grows by as much as A's quiet anchor moved before its first fire (waitQuietShifted),
    // and covers 3 (w + H) + 60 s on the window the build publishes (L2).
    long long shiftMs = 0;
    MaxPublishedWindow capWindow;
    const auto capMs = [&sc, &capWindow]()
    {
        return std::max<long long>(170000,
                                   3 * (capWindow(sc, "A", ackStallW0Ms()) + 10000) + 60000);
    };
    while (msSince(t0) < capMs() + shiftMs && sc.events().invalidationsOf(a.urlh).empty())
    {
        const auto fires = sc.firesOn("A");
        if (fires.empty())
        {
            shiftMs = std::min<long long>(quietShiftMs(sc, "A", silenceStart(sc, "A")), 170000);
        }
        if (fires.size() > seenFires)
        {
            seenFires = fires.size();
            sc.heal("A");
            std::this_thread::sleep_for(std::chrono::seconds(3));
            SilenceSpec s;
            s.target = "A";
            s.kind = Silence::RecvSwallow;
            s.healOnFire = false;
            s.at = ArmAt::Manual;
            sc.arm(s);
        }
        if (fires.empty() && sc.firstOpen("A") &&
            quietFor(sc, "A", silenceStart(sc, "A"), neverWindowOf(sc, "A")))
        {
            break;
        }
        std::this_thread::sleep_for(Ms(200));
    }
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    sc.heal("A");
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const auto fires = sc.firesOn("A");
    std::string detail = "fires=" + std::to_string(fires.size()) +
                         " invalidations=" + std::to_string(inv.size()) + " " +
                         serverFramesText(sc, "A", silenceStart(sc, "A"));
    if (fires.empty())
    {
        return sc.report(Outcome::Red, "signature=NO_FIRE_ON_TARGET " + detail);
    }
    long long maxEpisode = 0;
    for (const auto& l: sc.echo().lines(kL2Marker, sc.releasedAt()))
    {
        if (lineField(l.text, "urlh") == a.urlh)
        {
            maxEpisode =
                std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
        }
    }
    bool green = inv.size() == 1 && maxEpisode == 3 && sc.lines(kL3Marker, "urlh=" + a.urlh) == 1;
    detail += " maxEpisode=" + std::to_string(maxEpisode);
    green = waitAllFinished(sc, 150000) && green;
    const auto afterAt = sc.recordRestart("A");
    green = green && afterAt.has_value();
    const auto mo =
        sc.verify({"A"},
                  green,
                  inv.empty() ? std::map<std::string, Clock::time_point>{} :
                                std::map<std::string, Clock::time_point>{{"A", inv.front().t}});
    detail += " MO+RO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// S-quit-a/b/c: quit at `when`, relaunch, complete; MO (RO for SQuitC). The quit time is
// recorded and bounded.
enum class QuitAt
{
    MidStall, // a: the target stalled for w / 2 after its arm
    InReHandshake, // b: inside the post-fire reconnect handshake
    AtInvalidation, // c: at the target's invalidation
};

bool runQuitCell(StallScenario& sc, const QuitAt when)
{
    const RoleFile a = sc.file("A");
    auto* relay = sc.relayIf();
    bool reached = false;
    Clock::time_point invalidatedAt{};
    switch (when)
    {
        case QuitAt::MidStall:
            reached = sc.waitFor(
                [&sc]()
                {
                    const auto t = sc.armedAt("A");
                    return t && msSince(*t) > ackStallW0Ms() / 2;
                },
                90000);
            break;
        case QuitAt::InReHandshake:
        {
            bool held = false;
            reached = waitQuietShifted(
                sc,
                {"A"},
                silenceAnchor(sc),
                [&]()
                {
                    const auto fires = sc.firesOn("A");
                    if (fires.empty())
                    {
                        return false;
                    }
                    if (!held)
                    {
                        // The reconnect's CONNECT is held before TLS: the handshake hangs.
                        relay->armHostAtConnect(hostOf(a.url),
                                                relayArm(::sdk_test::RelayMode::HoldBoth, 0));
                        held = true;
                    }
                    return sc.events().handshakesTo(a.url, fires.front().t) > 0;
                },
                [&sc]()
                {
                    return neverWindowOf(sc, "A") + 30000;
                });
            break;
        }
        case QuitAt::AtInvalidation:
        {
            MaxPublishedWindow capWindow;
            reached = waitQuietShifted(
                sc,
                {"A"},
                silenceAnchor(sc),
                [&]()
                {
                    const auto inv = sc.events().invalidationsOf(a.urlh);
                    if (!inv.empty())
                    {
                        invalidatedAt = inv.front().t;
                    }
                    return !inv.empty();
                },
                [&sc, &capWindow]()
                {
                    return 3 * (capWindow(sc, "A", ackStallW0Ms()) + 10000) + 120000;
                });
            break;
        }
    }
    CELLSB_REQUIRE_VALID(sc, "A");
    if (!reached)
    {
        if (relay)
        {
            relay->disarmHost(hostOf(a.url));
        }
        return sc.report(Outcome::Red,
                         "signature=QUIT_POINT_NOT_REACHED " +
                             serverFramesText(sc, "A", silenceStart(sc, "A")));
    }
    if (relay)
    {
        relay->disarmHost(hostOf(a.url));
    }
    if (when == QuitAt::AtInvalidation)
    {
        (void)sc.recordRestart("A");
    }
    const long long quitMs = sc.quitRelaunch(/*viaRelay=*/false);
    if (quitMs < 0)
    {
        return false;
    }
    const bool done = waitAllFinished(sc, 240000);
    // The SDK-6515 quit bound is not fixed: record it, and treat a quit over 60 s as a hang.
    bool green = done && quitMs <= 60000;
    for (const auto& f: sc.files())
    {
        green = green && sc.completed(f.role.id);
    }
    std::set<std::string> restarted;
    std::map<std::string, Clock::time_point> restartAt;
    if (when == QuitAt::AtInvalidation)
    {
        restarted.insert("A");
        restartAt["A"] = invalidatedAt;
    }
    const auto mo = sc.verify(restarted, green, restartAt);
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther,
                     "quitMs=" + std::to_string(quitMs) + " MO=" + mo.str());
}

// S-class-vs-pinned: a silent class pool beside a healthy pinned upload keeps the engine gate:
// no fire while the pinned acks flow; after they stop, MF against the engine gate.
bool runClassVsPinnedCell(StallScenario& sc)
{
    waitFiresOrNever(sc, {"F"}, 240000);
    CELLSB_REQUIRE_VALID(sc, "F");
    const auto fires = sc.firesOn("F");
    const std::string frames = serverFramesText(sc, "F", silenceStart(sc, "F"));
    if (fires.empty())
    {
        return sc.report(Outcome::RedOther, "nofire " + frames);
    }
    const bool finished = waitAllFinished(sc, 150000);
    TargetEval t = evalTarget(sc, "F", /*pinnedGate=*/false);
    // The pinned upload's last credit precedes the fire by at least W0.
    const RoleFile p = sc.file("P");
    const auto pLast = sc.events().lastCredit(p.fileno);
    const long long sincePinnedMs = pLast ? msBetween(*pLast, fires.front().t) : -1;
    const bool green =
        finished && targetGreen(t) && (sincePinnedMs < 0 || sincePinnedMs + 600 >= ackStallW0Ms());
    const auto mo = sc.verify({}, green);
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther,
                     evalText(t) + " pinnedLastCreditToFireMs=" + std::to_string(sincePinnedMs) +
                         " " + frames + " MO=" + mo.str());
}

} // namespace

#endif // NDEBUG

// =============================================================================================
// MR suite: seam cells
// =============================================================================================

TEST_F(SdkWsUploadPinnedStallTest, SClass_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SClass_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SClass_Seam";
    spec.conns = 2;
    spec.roles = {freshRole("F", SizeRole::Big, 128 * kMiB)};
    spec.silences = {capSilence("F", kCap4M, true, ArmAt::Bound)};
    spec.expect = {'G', 'G', 'G', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"F"};
    o.pinnedGate = false;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin1g_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1g_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin1g_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Big, 24 * kMiB)};
    spec.silences = {poolRateGated(capSilence("A", kCap4M))};
    spec.gateCapBps = kGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = slotPasses({{"A", "B"}});
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin1s_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1s_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin1s_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 512 * kKiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  freshRole("F1", SizeRole::Big, siblingBytes()),
                  freshRole("F2", SizeRole::Small, 3 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = siblingsFlowAtFire("A");
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin2_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 768 * kKiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  restoredRole("W2", SizeRole::Small, 3 * kMiB),
                  freshRole("F1", SizeRole::Big, 24 * kMiB)};
    // B is a small-class file (< 5 MiB): silenced from its first byte, armed before the release
    // with SendCap 0 (a hard cut: the first curlSend of a connection is refused too, so no frame
    // of B leaves on any OS; a cap > 0 lets the first call through, and on Windows whole small
    // frames leave and credit in it). B never credits and never finishes before its fire,
    // whatever the staging, the gate time or the ack cadence (a gate needing 3 credits cannot
    // leave a file of 3-9 chunks any runway). Its window comes from the engine while A and F1
    // credit, then from the history (a floor window is INVALID_STAGING). (zw2SeamSpec silences
    // the same B from before the release with SendBlock instead.) A is armed at its pool-rate
    // gate under the gate cap, kept at kGateCapBps / 2 as registered before (it was sized for B's
    // gate; A's runway is printed on its arm line).
    SilenceSpec b = capSilence("B", 0);
    b.rateSrc = {"engine", "hist"};
    spec.silences = {poolRateGated(capSilence("A", kCap4M)), b};
    spec.gateCapBps = kGateCapBps / 2;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A", "B"};
    o.extra = slotPasses({{"A", "W1"}, {"B", "W2"}});
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinWait_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinWait_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinWait_Seam";
    // A holds the class slot; W1 waits behind it and is silent from its first byte: W1's pool
    // never has a rate of its own, and once A's credits stop its window comes from the engine
    // history. A runs under an app cap so its credits always span more than 2.5 s (
    // uncapped, a fast link finishes A in about 1 s and the cell becomes the cold W_MAX cell);
    // the floor regime is the local SPinWaitCold_Seam, here INVALID_STAGING.
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB)};
    // SendCap 0: the first curlSend of a connection is refused too, so no frame leaves on any OS (a
    // cap > 0 lets it through, and on Windows whole frames credit in it).
    SilenceSpec w1 = capSilence("W1", 0);
    w1.rateSrc = {"engine", "hist"};
    spec.silences = {w1};
    spec.capBps = kWarmCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"W1"};
    // MD as registered: <= last accept + w + 3 s, w as the build logs it.
    o.capMs = 180000;
    o.extra = allOf({noHandshakeWhileWaiting("W1"), detection("W1", w1.rateSrc)});
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

// Row 28, cold run (local): A is the only restored file and is silent from its first byte, so
// nothing ever credits after the relaunch: no pool, engine or history rate, the floor window
// (W_MAX). MD: rateSrc=floor, fire <= last accept + W_MAX + 3 s (603 s); MF, MP, MO.
TEST_F(SdkWsUploadPinnedStallTest, SPinWaitCold_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinWaitCold_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinWaitCold_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 24 * kMiB)};
    SilenceSpec s = capSilence("A", kCapNoCredit);
    s.rateSrc = {"floor"};
    spec.silences = {s};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.capMs = kColdWindowMs + 3000 + 2 * 60000;
    o.extra = detection("A", s.rateSrc);
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

// Extended (~35 min on a2): SPinWaitCold_Seam never healed. A (the only file that could
// credit) is silent from its first byte; B waits behind it in its class. Exactly 3 episodes at the
// floor window, 1 L3 <= 3 (W_MAX + H) + 60 s, the restart on a fresh URL completes, RO, MQ (B
// admitted <= 5 s after A's slot is released).
TEST_F(SdkWsUploadPinnedStallTest, SPinColdForever_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinColdForever_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinColdForever_Seam";
    spec.conns = 2;
    spec.roles = {restoredRole("A", SizeRole::Big, 24 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    SilenceSpec s = capSilence("A", kCapNoCredit, /*healOnFire=*/false);
    s.rateSrc = {"floor"};
    spec.silences = {s};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, spec.conns, /*coldWindow=*/true));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinT0_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinT0_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinT0_Seam";
    // A is silent from its first byte while siblings upload (engine not quiet).
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB),
                  freshRole("F1", SizeRole::Big, siblingBytes()),
                  freshRole("F2", SizeRole::Big, siblingBytes())};
    // SendCap 0: the first curlSend of a connection is refused too, so no frame leaves on any OS (a
    // cap > 0 lets it through, and on Windows whole frames credit in it).
    spec.silences = {capSilence("A", 0)};
    spec.expect = {'-', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    // Detected from R_eng per head: within the window bound, not at W_MAX.
    o.extra = detection("A", {"engine"});
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinForever_Seam_C2)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinForever_Seam_C2___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinForever_Seam_C2";
    spec.conns = 2;
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {poolRateGated(capSilence("A", kCap4M, /*healOnFire=*/false))};
    spec.gateCapBps = kGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, spec.conns));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinForever_Seam_C8)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinForever_Seam_C8___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinForever_Seam_C8";
    spec.conns = 8;
    spec.roles = {restoredRole("A", SizeRole::Big, 64 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {poolRateGated(capSilence("A", kCap4M, /*healOnFire=*/false))};
    spec.gateCapBps = kGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, spec.conns));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SDup_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SDup_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SDup_Seam";
    // The server holds the bytes but its acks are lost: resends are duplicates.
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    SilenceSpec sw;
    sw.target = "A";
    sw.kind = Silence::RecvSwallow;
    sw.healOnFire = true;
    spec.silences = {poolRateGated(sw)};
    spec.gateCapBps = kGateCapBps;
    spec.expectedGateEvents = kSDupGateEvents;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runDupCell(sc));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinSlowHonour_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinSlowHonour_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): this cell also judges the time after its last hold, which the
    // test does not control; a real server that stays silent there fails it with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinSlowHonour_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 96 * kMiB),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB)};
    spec.silences = {poolRateGated(blockSilence("A", 0, ArmAt::PoolRate))};
    spec.gateCapBps = kGateCapBps;
    // The cap stays after the arm, so after the phase-1 heal A cannot finish
    // before the phase-2 block whatever the link (75 MiB went in 3 s on a fast agent, uncapped).
    spec.capBps = kGateCapBps;
    spec.expect = {'-', 'R', '-', 'G'};
    // Phase 2's L7 would be the old release during a send.
    spec.expect.a2noRev64 = 'R';
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runSlowHonourCell(sc));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinSlowBlockedSend_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinSlowBlockedSend_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): this cell also judges the time after its last hold, which the
    // test does not control; a real server that stays silent there fails it with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinSlowBlockedSend_Seam";
    // One admitted restored file on one connection, so the URL-scoped block holds every send.
    // At the 1 MiB/s app cap the 2.5 s of credits before the first block confirm ~3 MiB on top of
    // the staged bytes, so >= 10 MiB (>= 10 whole 1 MiB chunks) remain. A block of w + 3 s
    // (>= 8 s) lets at most one or two chunks through, so A needs >= 4 blocks (about 10): a0 and a1
    // complete in about 100 s, inside the 300 s limit.
    spec.conns = 1;
    spec.capBps = static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB)};
    spec.silences = {blockSilence("A", 0, ArmAt::Manual)};
    spec.expect = {'G', 'G', '-', 'G'};
    spec.expect.a2noS3 = 'R'; // NO_COMPLETION
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runSlowBlockedSendCell(sc, 300000));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinIdleThenSend_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinIdleThenSend_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): this cell also judges the time after its last hold, which the
    // test does not control; a real server that stays silent there fails it with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinIdleThenSend_Seam";
    // One restored file on one connection at a 1 MiB/s app cap. Once its rate is known the cap
    // is lowered 20x: the next 1 MiB grant waits about 20 s with nothing in flight, longer than
    // the window, and the first frame after the wait is held 0.5 s inside its send. The cap is
    // lifted again after that frame.
    spec.conns = 1;
    spec.capBps = static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB)};
    spec.expect = {'G', 'G', '-', 'G'};
    spec.expect.a2noS1 = 'R'; // FIRE_AFTER_IDLE
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    ::mega::MegaApi& api = sc.api();
    IdleThenSendOps ops;
    ops.hold = [&api]()
    {
        api.setMaxUploadSpeed(static_cast<long long>(kMiB) / 20);
        return true;
    };
    ops.afterBlock = [&api]()
    {
        api.setMaxUploadSpeed(static_cast<long long>(kMiB));
    };
    EXPECT_TRUE(runIdleThenSendCell(sc, ops, 300000));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, FP_SlowRelay)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.FP_SlowRelay___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifdef __APPLE__
    // macOS: extended-local (R6775_EXTENDED=1). On macOS loopback the relay's 8 KB/s reader leaves
    // the client with no accepted byte for more than 30 s (W0 = 30 s): a silent connection by the
    // watchdog's rule, so the cell reports INVALID_STAGING there.
    WS_CELLSB_REQUIRE_EXTENDED();
#endif
    // Local-only (R6775_LOCAL=1): it registers 0 fires over the whole slow file, including periods
    // the relay does not hold; a real server that stays silent there fails it, no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
#ifndef _WIN32
    // W0 = 30 s on Linux: three times the relay's slowest accept gap seen (9.1 s), still below
    // the product's 45 s.
    ScopedAckStallSeconds w0(30);
#endif
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_SlowRelay";
    // One restored file on one connection through the relay, 1 MiB/s app cap; once its rate is
    // known its tunnel forwards 8 KB/s until 2 MiB more are confirmed (about 260 s) or 400 s
    // passed, then the link is fast again.
    // Linux: the relay's accept gaps on an 8 KB/s link reach 9.1 s, above the hooked W0 of 5 s, so
    // W0 is 30 s there (accept gaps <= W0 / 3, measured by the cell as validity). macOS loopback
    // gaps exceed 30 s (see above). Registered: 0 fires, 0 L7, 0 L3.
    spec.conns = 1;
    spec.capBps = static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB)};
    spec.useRelay = true;
    spec.expect = {'G', 'G', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runSlowRelayCell(sc, *relay(), 8000, 2 * kMiB, 400000, 900000));
#endif
}

// r67d (rule D), local: a slow link after a heal (runSlowAfterHealCell). One restored file on one
// connection through the relay under a 1 MiB/s app cap; its tunnel is held once its pool rate is
// known, the first fire heals it, and the reconnect forwards 8 KB/s until 2 MiB more are
// confirmed or 400 s passed. W0 is the cells' hook (5 s); FP_SlowAfterHeal_W45 runs W0 = 45 s.
TEST_F(SdkWsUploadPinnedStallTest, FP_SlowAfterHeal)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.FP_SlowAfterHeal___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_SlowAfterHeal";
    spec.conns = 1;
    spec.capBps = static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB)};
    spec.useRelay = true;
    spec.expect = {'-', '-', 'G', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runSlowAfterHealCell(sc, *relay(), 8000, 2 * kMiB, 400000, 900000));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, FP_SlowAfterHeal_W45)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.FP_SlowAfterHeal_W45___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ScopedAckStallSeconds w0(45);
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_SlowAfterHeal_W45";
    spec.conns = 1;
    spec.capBps = static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB)};
    spec.useRelay = true;
    spec.expect = {'-', '-', 'G', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runSlowAfterHealCell(sc, *relay(), 8000, 2 * kMiB, 400000, 900000));
#endif
}

#ifndef NDEBUG
namespace
{

// Row 33: A's worker is held inside its send until its turn passed (the Schannel zero-window
// block); W1 waits in A's class; F1 is traffic of another class.
ScenarioSpec zwWinSeamSpec(const std::string& cell)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB),
                  freshRole("F1", SizeRole::Small, 3 * kMiB)};
    spec.silences = {poolRateGated(blockSilence("A", 0, ArmAt::PoolRate))};
    spec.gateCapBps = kGateCapBps;
    return spec;
}

// Row 34: two blocked holders, one per class (A big, B small), each with a waiter (W1, W2).
ScenarioSpec zw2SeamSpec(const std::string& cell)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 768 * kKiB),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB),
                  restoredRole("W2", SizeRole::Small, 3 * kMiB),
                  freshRole("F1", SizeRole::Big, siblingBytes())};
    // Staged warm: with both admitted files silent and nothing else crediting they were the
    // cold cohort (floor, W_MAX). A is armed at its pool-rate gate (a window of its own). B is
    // small: blocked from its first send (its few chunks could all leave before a later arm), so
    // its window comes from the engine: the fresh helper F1 keeps crediting under the app cap
    // (kept after the arm) and is not judged. A floor window on either is INVALID_STAGING.
    SilenceSpec b = blockSilence("B", 0, ArmAt::BeforeRelease);
    b.rateSrc = {"engine", "hist"};
    spec.silences = {poolRateGated(blockSilence("A", 0, ArmAt::PoolRate)), b};
    spec.gateCapBps = kGateCapBps;
    spec.capBps = kGateCapBps;
    return spec;
}

} // namespace
#endif

// SPinZwWin_Seam and SPin2Zw_Seam, MR: the send-stuck window hooked to 60 s
// (onWsSendStuckWindowDs): the stuck holder gives its turn away with reason=turn sendStuck=1 (the
// _SeamStuck twins keep the product's 10 min).
TEST_F(SdkWsUploadPinnedStallTest, SPinZwWin_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwWin_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    ScenarioSpec spec = zwWinSeamSpec("SPinZwWin_Seam");
    spec.expect = {'R', 'R', '-', 'S'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runZeroWindowCell(sc, {"A"}, {{"A", "W1"}}, ScopedSendStuckWindow::available()));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2Zw_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2Zw_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    ScenarioSpec spec = zw2SeamSpec("SPin2Zw_Seam");
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runZeroWindowCell(sc,
                                  {"A", "B"},
                                  {{"A", "W1"}, {"B", "W2"}},
                                  ScopedSendStuckWindow::available()));
#endif
}

// SPinZwWin_Seam and SPin2Zw_Seam, EXT (the product's timers): the holder stuck in its send with no
// progress yields after 10 min with reason=turn sendStuck=1 (about 10 min + a pass; T/o 15 min).
// RED on a2-stuck (the send-stuck yield reverted): SLOT_HELD.
TEST_F(SdkWsUploadPinnedStallTest, SPinZwWin_SeamStuck)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwWin_SeamStuck___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec = zwWinSeamSpec("SPinZwWin_SeamStuck");
    spec.expect = {'R', 'R', '-', 'S'};
    spec.expect.a2noStuck = 'R';
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runZeroWindowCell(sc, {"A"}, {{"A", "W1"}}, /*stuckHooked=*/false));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2Zw_SeamStuck)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2Zw_SeamStuck___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec = zw2SeamSpec("SPin2Zw_SeamStuck");
    spec.expect = {'R', 'R', '-', 'G'};
    spec.expect.a2noStuck = 'R';
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(
        runZeroWindowCell(sc, {"A", "B"}, {{"A", "W1"}, {"B", "W2"}}, /*stuckHooked=*/false));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SInt_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SInt_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): this cell also judges the time after its last hold, which the
    // test does not control; a real server that stays silent there fails it with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SInt_Seam";
    // 8 holds of 2 x 4 MiB each, past the MAC fold (> 97.5 MiB).
    spec.roles = {restoredRole("A", SizeRole::Big, 160 * kMiB)};
    spec.silences = {poolRateGated(capSilence("A", kCap4M, true))};
    spec.gateCapBps = kGateCapBps;
    // L5: the cap stays after the arm, so A keeps bytes for all 8 holds whatever the link
    // (uncapped, a fast link uploads tens of MiB between a heal and the next re-arm).
    spec.capBps = kGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runIntermittentSeamCell(sc, 8));
#endif
}

// =============================================================================================
// MR suite: REAL cells (CONNECT relay, per-tunnel arming at open)
// =============================================================================================

TEST_F(SdkWsUploadPinnedStallTest, SPin1g_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1g_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin1g_Real";
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 24 * kMiB)};
    spec.silences = {poolRateGated(relaySilence("A", holdBothGreenArm()))};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = slotPasses({{"A", "B"}});
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin2_Real";
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 768 * kKiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  restoredRole("W2", SizeRole::Small, 3 * kMiB),
                  freshRole("F1", SizeRole::Big, 24 * kMiB)};
    // B is small: held from its first byte (it could finish sending before a later arm).
    spec.silences = {
        poolRateGated(relaySilence("A", holdBothGreenArm())),
        relaySilence("B",
                     relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll),
                     true,
                     ArmAt::BeforeRelease)};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A", "B"};
    o.extra = slotPasses({{"A", "W1"}, {"B", "W2"}});
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinForever_Real_C8)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinForever_Real_C8___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinForever_Real_C8";
    spec.conns = 8;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    // URL-scoped: every reconnect of A is held again until its invalidation. Armed once all C
    // connections of A are open (else INVALID_STAGING); the hold fills them.
    spec.silences = {
        allConnsOpen(poolRateGated(relaySilence("A", holdBothGreenArm(), /*healOnFire=*/false)))};
    spec.useRelay = true;
    spec.gateCapBps = kForeverGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, spec.conns));
#endif
}

// Windows (Schannel) zero-window cells: a worker blocked inside curl_ws_send. They need the
// SDK-6515 engine pin to quit safely with a blocked worker.
TEST_F(SdkWsUploadPinnedStallTest, SPinZwWin_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwWin_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef _WIN32
    GTEST_SKIP() << "Windows only (Schannel zero-window send block)";
#else
    if (!::mega::test::wsupload::kHasSdk6515Pin)
    {
        GTEST_SKIP() << "needs the SDK-6515 pin";
    }
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinZwWin_Real";
    // MR: the send-stuck window hooked to 60 s; the holder yields reason=turn
    // sendStuck=1.
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB),
                  freshRole("F1", SizeRole::Small, 3 * kMiB)};
    spec.silences = {
        poolRateGated(relaySilence("A", relayArm(::sdk_test::RelayMode::StallUp), false))};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'S'};
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runZeroWindowCell(sc, {"A"}, {{"A", "W1"}}, ScopedSendStuckWindow::available()));
#endif
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinZwPileupWin)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwPileupWin___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef _WIN32
    GTEST_SKIP() << "Windows only (Schannel zero-window send block)";
#else
    if (!::mega::test::wsupload::kHasSdk6515Pin)
    {
        GTEST_SKIP() << "needs the SDK-6515 pin";
    }
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    // A holder stuck in its send does not release the slot (0 L7); it gives its turn
    // away with reason=turn sendStuck=1 once it had no progress for the send-stuck window, hooked
    // to 60 s (MR), so the pile-up grows by at most one stuck pool per window:
    // S(t) <= min(N, 1 + floor((t - t1) / min(T_stuck, W_MAX))).
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    ScenarioSpec spec;
    spec.cell = "SPinZwPileupWin";
    spec.conns = 2;
    // N = 4 restored files of one class, each stalled (STALL_UP) once its own pool has a rate
    // (stalled from the first send they were the cold cohort, W_MAX, and 0 L2 in the window).
    spec.roles = {restoredRole("P1", SizeRole::Big, 24 * kMiB),
                  restoredRole("P2", SizeRole::Big, 24 * kMiB),
                  restoredRole("P3", SizeRole::Big, 24 * kMiB),
                  restoredRole("P4", SizeRole::Big, 24 * kMiB)};
    for (const auto& id: {"P1", "P2", "P3", "P4"})
    {
        spec.silences.push_back(
            poolRateGated(relaySilence(id, relayArm(::sdk_test::RelayMode::StallUp), false)));
    }
    spec.gateCapBps = kGateCapBps;
    spec.useRelay = true;
    spec.expect = {'-', '-', '-', 'S'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // Four turns of (gate + T_stuck) and a pass each; judged as its seam twin (runPileupCell).
    EXPECT_TRUE(runPileupCell(sc, {"P1", "P2", "P3", "P4"}, ScopedSendStuckWindow::available()));
#endif
#endif
}

// Row 39b, the seam twin of SPinZwPileupWin on every platform (BLOCK-U emulates the Windows
// block): N = 4 restored files of one class at C = 2, each blocked inside its send once its own
// pool has a rate, the send-stuck window hooked to 60 s, so >= 2 held-stuck holders share the class
// (3 after about 190 s). Judged by runPileupCell (row 39, C1-C9, MO); about 5 min + staging.
// RED on a2-stuck (no send-stuck yield): SLOT_HELD.
TEST_F(SdkWsUploadPinnedStallTest, SPinZwPileup_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwPileup_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): it expects exactly N - 1 yields, which holds only if, at the
    // final heal, the real server lets P4's send progress before P1-P3's frames arrive; when they
    // arrive first, P4 also yields (a correct yield) and it fails with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    ScenarioSpec spec;
    spec.cell = "SPinZwPileup_Seam";
    spec.conns = 2;
    for (const char* id: {"P1", "P2", "P3", "P4"})
    {
        spec.roles.push_back(restoredRole(id, SizeRole::Big, 24 * kMiB));
        spec.silences.push_back(poolRateGated(blockSilence(id, 0, ArmAt::PoolRate)));
    }
    spec.gateCapBps = kGateCapBps;
    spec.expect = {'-', '-', '-', 'S'};
    spec.expect.a2noStuck = 'R';
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runPileupCell(sc, {"P1", "P2", "P3", "P4"}, ScopedSendStuckWindow::available()));
#endif
}

// =============================================================================================
// MR suite: relay positive controls (single-file class pool; the gate that makes REAL valid)
// =============================================================================================

TEST_F(SdkWsUploadPinnedStallTest, RelayControl_Forward)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.RelayControl_Forward___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "RelayControl_Forward";
    spec.roles = {freshRole("F", SizeRole::Big, 24 * kMiB)};
    spec.useRelay = true;
    spec.expect = {'G', 'G', 'G', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runRelayControl(sc, *relay(), ::sdk_test::RelayMode::Forward));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, RelayControl_HoldBoth)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.RelayControl_HoldBoth___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "RelayControl_HoldBoth";
    spec.roles = {freshRole("F", SizeRole::Big, 256 * kMiB)};
    spec.silences = {relaySilence("F", holdBothGreenArm())};
    spec.useRelay = true;
    spec.expect = {'G', 'G', 'G', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runRelayControl(sc, *relay(), ::sdk_test::RelayMode::HoldBoth));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, RelayControl_StallUp)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.RelayControl_StallUp___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifdef _WIN32
    if (!::mega::test::wsupload::kHasSdk6515Pin)
    {
        GTEST_SKIP() << "needs the SDK-6515 pin";
    }
#endif
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "RelayControl_StallUp";
    spec.roles = {freshRole("F", SizeRole::Big, 256 * kMiB)};
    spec.silences = {relaySilence("F", relayArm(::sdk_test::RelayMode::StallUp))};
    spec.useRelay = true;
    spec.expect = {'G', 'G', 'G', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runRelayControl(sc, *relay(), ::sdk_test::RelayMode::StallUp));
#endif
}

// =============================================================================================
// Extended-local cells (R6775_EXTENDED=1)
// =============================================================================================

#ifndef NDEBUG
namespace
{

// Shared scenario bodies of the REAL twins of the MR seam cells.
ScenarioSpec pin1gReal(const std::string& cell, const int conns)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 24 * kMiB)};
    spec.silences = {poolRateGated(relaySilence("A", holdBothGreenArm()))};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    return spec;
}

ScenarioSpec pin2Real(const std::string& cell,
                      const int conns,
                      const ::sdk_test::RelayArm arm,
                      const bool healOnFire)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 768 * kKiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  restoredRole("W2", SizeRole::Small, 3 * kMiB),
                  freshRole("F1", SizeRole::Big, 24 * kMiB)};
    ::sdk_test::RelayArm smallArm = arm;
    if (smallArm.mode == ::sdk_test::RelayMode::HoldBoth)
    {
        smallArm.absorbBytes = ::sdk_test::kRelayAbsorbAll;
    }
    spec.silences = {poolRateGated(relaySilence("A", arm, healOnFire)),
                     relaySilence("B", smallArm, healOnFire, ArmAt::BeforeRelease)};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    return spec;
}

ScenarioSpec pinWaitReal(const std::string& cell, const int conns)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB)};
    // Armed at W1's first OPEN (every tunnel of its URL, at open): silent from the first byte. A
    // runs under an app cap so its credits span more than 2.5 s (the engine|hist regime; L4).
    SilenceSpec w1 =
        relaySilence("W1",
                     relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll),
                     true,
                     ArmAt::BeforeRelease);
    w1.rateSrc = {"engine", "hist"};
    spec.silences = {w1};
    spec.capBps = kWarmCapBps;
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    return spec;
}

ScenarioSpec pin1sReal(const std::string& cell)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB + 512 * kKiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  freshRole("F1", SizeRole::Big, siblingBytes()),
                  freshRole("F2", SizeRole::Small, 3 * kMiB)};
    spec.silences = {poolRateGated(relaySilence("A", holdBothGreenArm()))};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    return spec;
}

ScenarioSpec foreverReal(const std::string& cell, const int conns, const ::sdk_test::RelayArm arm)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {allConnsOpen(poolRateGated(relaySilence("A", arm, /*healOnFire=*/false)))};
    spec.useRelay = true;
    spec.gateCapBps = kForeverGateCapBps;
    spec.expect = {'R', 'R', '-', 'G'};
    return spec;
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadPinnedStallTest, SClass_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SClass_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SClass_Real";
    spec.roles = {freshRole("F", SizeRole::Big, 256 * kMiB)};
    spec.silences = {relaySilence("F", holdBothGreenArm())};
    spec.useRelay = true;
    spec.expect = {'G', 'G', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"F"};
    o.pinnedGate = false;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin1s_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1s_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    StallScenario sc(*this, pin1sReal("SPin1s_Real"), relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = siblingsFlowAtFire("A");
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinWait_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinWait_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    StallScenario sc(*this, pinWaitReal("SPinWait_Real", 2), relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"W1"};
    o.extra = allOf({noHandshakeWhileWaiting("W1"), detection("W1", {"engine", "hist"})});
    addLeftoverOracle(o, "W1", /*requirePartial=*/false);
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin1g_Real_C3)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1g_Real_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pin1gReal("SPin1g_Real_C3", 3);
    spec.expect = {'R', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = slotPasses({{"A", "B"}});
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2_Real_C3)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2_Real_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pin2Real("SPin2_Real_C3", 3, holdBothGreenArm(), true);
    spec.expect = {'R', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A", "B"};
    o.extra = slotPasses({{"A", "W1"}, {"B", "W2"}});
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinWait_Real_C3)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinWait_Real_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pinWaitReal("SPinWait_Real_C3", 3);
    spec.expect = {'R', '-', '-', 'G'};
    spec.expect.a2noRAF = 'R';
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"W1"};
    o.extra = allOf({noHandshakeWhileWaiting("W1"), detection("W1", {"engine", "hist"})});
    addLeftoverOracle(o, "W1", /*requirePartial=*/false);
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

// r67d (rule D), MR: a partial heal (REAL relay). The SPinWait_Real_C3 shape: W1 waits behind A and
// its tunnels absorb everything from its first byte, the 2 MiB/s app cap staggers the sends of its
// C = 3 connections, so the first fire takes only the connection whose sends stopped first; the
// relay heals per connection (its target stops arming new tunnels, the old ones stay held), so
// only the fired connection reconnects and its re-sends are the pool's only credits. Every
// connection left from the first fire is fired on within that fire's window + 5 s of the pool's
// newest frame (registered RED: LEFTOVER_NOT_FIRED), with sameStall=1, a window <= 1.2 x the
// first and one episode per wave; W1 completes; MO. A first fire that took every connection with
// bytes in flight is INVALID_STAGING. (The URL seam cannot build this shape: with its frames
// swallowed the server holds the bytes, and the completion token comes right after the heal with
// chunk MACs missing, event 800042, as in SDup_Seam.)
TEST_F(SdkWsUploadPinnedStallTest, SPinPartialHeal_Relay)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinPartialHeal_Relay___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pinWaitReal("SPinPartialHeal_Relay", 3);
    spec.expect = {'R', 'R', 'G', 'G'};
    spec.expect.a2noRAF = 'R';
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"W1"};
    o.extra = allOf({noHandshakeWhileWaiting("W1"), detection("W1", {"engine", "hist"})});
    addLeftoverOracle(o, "W1", /*requirePartial=*/true);
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

// r67d, local: the same at C = 8 with a 48 MiB W1: every leftover within the bound and every
// wave's window <= 1.2 x the first's. Under rule D the leftovers whose send clock is older than the
// pool's newest frame fire in the first pass their gate opens: >= 2 waves (fewer: INVALID_STAGING);
// U9g pins the rate over three waves.
TEST_F(SdkWsUploadPinnedStallTest, SPinPartialHeal_Relay_C8)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinPartialHeal_Relay_C8___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pinWaitReal("SPinPartialHeal_Relay_C8", 8);
    spec.roles[1] = restoredRole("W1", SizeRole::Big, 48 * kMiB);
    spec.expect = {'R', 'R', 'G', 'G'};
    spec.expect.a2noRAF = 'R';
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"W1"};
    o.capMs = 240000;
    o.extra = allOf({noHandshakeWhileWaiting("W1"), detection("W1", {"engine", "hist"})});
    addLeftoverOracle(o, "W1", /*requirePartial=*/true, /*minWaves=*/2);
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinForever_Real_C2)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinForever_Real_C2___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    StallScenario sc(*this, foreverReal("SPinForever_Real_C2", 2, holdBothGreenArm()), relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, 2));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinT0_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinT0_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinT0_Real";
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("B", SizeRole::Small, 4 * kMiB),
                  freshRole("F1", SizeRole::Big, siblingBytes()),
                  freshRole("F2", SizeRole::Big, siblingBytes())};
    spec.silences = {
        relaySilence("A",
                     relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll),
                     true,
                     ArmAt::BeforeRelease)};
    spec.useRelay = true;
    spec.expect = {'-', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = detection("A", {"engine"});
    o.finishMs = 180000;
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SDup_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SDup_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SDup_Real";
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    // HOLD_DOWN: the server gets every byte, its acks are held (resends are duplicates).
    spec.silences = {poolRateGated(relaySilence("A", relayArm(::sdk_test::RelayMode::HoldDown)))};
    spec.expectedGateEvents = kSDupGateEvents;
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runDupCell(sc));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinZwLin_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwLin_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifdef _WIN32
    GTEST_SKIP() << "Linux and macOS only (a zero-window peer gives AGAIN there)";
#endif
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    // STALL_UP scope=host: every reconnect stalls again; AGAIN -> honoured fires -> 3 episodes ->
    // the slot passes; no L7; RO.
    StallScenario sc(*this,
                     foreverReal("SPinZwLin_Real", 2, relayArm(::sdk_test::RelayMode::StallUp)),
                     relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    const bool ok = runForeverCell(sc, 2);
    EXPECT_EQ(sc.lines(kL7Marker), 0u) << "an L7 on a zero-window peer that returns AGAIN";
    EXPECT_TRUE(ok);
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2Zw_RealLin)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2Zw_RealLin___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifdef _WIN32
    GTEST_SKIP() << "Linux and macOS only (a zero-window peer gives AGAIN there)";
#endif
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pin2Real("SPin2Zw_RealLin", 2, relayArm(::sdk_test::RelayMode::StallUp), false);
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // The queue advances in both classes (each target invalidated after 3 episodes).
    const auto t0 = Clock::now();
    (void)waitQuietShifted(
        sc,
        {"A", "B"},
        silenceAnchor(sc),
        [&sc]()
        {
            return sc.finished("W1") && sc.finished("W2");
        },
        170000);
    std::string detail;
    bool anyFire = false;
    for (const auto& id: {"A", "B"})
    {
        const auto fires = sc.firesOn(id);
        anyFire = anyFire || !fires.empty();
        detail += std::string(id) + "{fires=" + std::to_string(fires.size()) + " invalidations=" +
                  std::to_string(sc.events().invalidationsOf(sc.file(id).urlh).size()) + " " +
                  serverFramesText(sc, id, silenceStart(sc, id)) + "} ";
    }
    if (!anyFire)
    {
        EXPECT_TRUE(sc.report(Outcome::Red, "signature=NO_FIRE_ON_TARGET " + detail));
        return;
    }
    bool green = sc.completed("W1") && sc.completed("W2") && sc.lines(kL7Marker) == 0;
    green = waitAllFinished(sc, 180000) && green;
    (void)sc.recordRestart("A");
    (void)sc.recordRestart("B");
    const auto mo = sc.verify({"A", "B"}, green);
    detail += "elapsedMs=" + std::to_string(msSince(t0)) + " MO+RO=" + mo.str();
    EXPECT_TRUE(sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin2Zw_Real)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin2Zw_Real___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef _WIN32
    GTEST_SKIP() << "Windows only (Schannel zero-window send block); see SPin2Zw_RealLin";
#else
    if (!::mega::test::wsupload::kHasSdk6515Pin)
    {
        GTEST_SKIP() << "needs the SDK-6515 pin";
    }
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pin2Real("SPin2Zw_Real", 2, relayArm(::sdk_test::RelayMode::StallUp), false);
    spec.roles.pop_back();
    // EXT: the product's timers, reason=turn sendStuck=1 after 10 min.
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(
        runZeroWindowCell(sc, {"A", "B"}, {{"A", "W1"}, {"B", "W2"}}, /*stuckHooked=*/false));
#endif
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinHs)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinHs___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinHs";
    spec.roles = {restoredRole("A", SizeRole::Big, 24 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    // Silent in the handshake: every CONNECT to A's host is held before TLS (absorb 0), armed
    // before the restore starts.
    SilenceSpec hs;
    hs.target = "A";
    hs.kind = Silence::RelayHost;
    hs.relay = relayArm(::sdk_test::RelayMode::HoldBoth, 0);
    hs.at = ArmAt::BeforeRelease;
    spec.silences = {hs};
    spec.useRelay = true;
    spec.expect = {'-', 'G', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runHandshakeInvalidationCell(sc, /*expectFireFirst=*/false));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinFail)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinFail___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinFail";
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {poolRateGated(relaySilence("A", holdBothGreenArm(), /*healOnFire=*/false))};
    spec.useRelay = true;
    spec.expect = {'-', 'R', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runHandshakeInvalidationCell(sc, /*expectFireFirst=*/true));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPin1conn)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPin1conn___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPin1conn";
    spec.roles = {restoredRole("A", SizeRole::Big, 64 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    SilenceSpec conn1 = capSilence("A", kCap4M);
    conn1.connLimit = 1;
    spec.silences = {conn1};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    // MF's pool gate is P's newest inbound: the fire comes only after A's other connection went
    // inbound-quiet for w.
    o.extra = [](StallScenario& sc2, std::string& why)
    {
        const auto fires = sc2.firesOn("A");
        why += "firesOnA=" + std::to_string(fires.size()) + " ";
        return fires.size() == 1;
    };
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinPause)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinPause___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinPause";
    spec.roles = {restoredRole("A", SizeRole::Big, 64 * kMiB),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runPauseCell(sc, spec.conns));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinPauseHealthy)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinPauseHealthy___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinPauseHealthy";
    // A healthy restored file paused for 2 windows (its connection stays open and idle), then
    // resumed; the first frame after the resume is held 0.5 s inside its send.
    spec.conns = 1;
    spec.capBps = 2 * static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB)};
    spec.expect = {'G', 'G', '-', 'G'};
    spec.expect.a2noS1 = 'R'; // FIRE_AFTER_IDLE
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    ::mega::MegaApi& api = sc.api();
    const int tag = sc.file("A").tag;
    IdleThenSendOps ops;
    ops.hold = [&api, tag]()
    {
        return pauseByTag(api, tag, true);
    };
    ops.resume = [&api, tag]()
    {
        return pauseByTag(api, tag, false);
    };
    ops.holdWindows = 2;
    EXPECT_TRUE(runIdleThenSendCell(sc, ops, 300000));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinQuotaHoldHealthy)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinQuotaHoldHealthy___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinQuotaHoldHealthy";
    // As SPinPauseHealthy, held by the SDK-6298 quota hold instead of a pause: the restore
    // folder's quota group is re-queried with less room than A still needs, then with plenty.
    spec.conns = 1;
    spec.capBps = 2 * static_cast<long long>(kMiB);
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB)};
    spec.expect = {'G', 'G', '-', 'G'};
    spec.expect.a2noS1 = 'R'; // FIRE_AFTER_IDLE
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    ::mega::MegaApi& api = sc.api();
    const int tag = sc.file("A").tag;
    const auto folder = ::mega::NodeHandle().set6byte(sc.uploadFolder());
    ::mega::test::wsupload::WsQuotaForceForeignClassification forceForeign;
    ::mega::test::wsupload::WsQuotaHoldChangedCapture holdChanged;
    ::mega::test::wsupload::WsTfsResultScript script;
    script.setDefaultPlan(::mega::test::wsupload::WsTfsResultScript::generous({folder}));
    IdleThenSendOps ops;
    ops.hold = [&api, &script, &holdChanged, folder, tag]()
    {
        script.setDefaultPlan(::mega::test::wsupload::WsTfsResultScript::withGroups(
            ::mega::WsTfsGroupBalances{{static_cast<::m_off_t>(kMiB), {folder}}}));
        return ::mega::test::wsupload::invokeWsQuotaInvalidateOnClientThread(api) &&
               holdChanged.waitForHold(tag, std::chrono::seconds(60));
    };
    ops.resume = [&api, &script, &holdChanged, folder, tag]()
    {
        script.setDefaultPlan(::mega::test::wsupload::WsTfsResultScript::generous({folder}));
        return ::mega::test::wsupload::invokeWsQuotaInvalidateOnClientThread(api) &&
               holdChanged.waitForRelease(tag, std::chrono::seconds(60));
    };
    ops.holdWindows = 2;
    EXPECT_TRUE(runIdleThenSendCell(sc, ops, 300000));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinTail)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinTail___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScopedTailCompletionWindow tail(ackStallW0Ds());
    ScenarioSpec spec;
    spec.cell = "SPinTail";
    spec.roles = {restoredRole("A", SizeRole::Big, 16 * kMiB),
                  restoredRole("W1", SizeRole::Big, 12 * kMiB),
                  restoredRole("W2", SizeRole::Big, 12 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    const RoleFile a = sc.file("A");
    DropFirstCompletion drop(a.fileno);
    (void)sc.waitFor(
        [&]()
        {
            return sc.finished("A") && sc.finished("W1") && sc.finished("W2");
        },
        170000);
    std::optional<Clock::time_point> tailAt;
    for (const auto& t: sc.events().tails())
    {
        if (t.key == std::to_string(a.fileno))
        {
            tailAt = t.t;
            break;
        }
    }
    const auto fires = sc.firesOn("A");
    std::string detail = std::string("dropped=") + (drop.dropped() ? "1" : "0") +
                         " tailRecovery=" + (tailAt ? "1" : "0") +
                         " firesOnA=" + std::to_string(fires.size());
    if (!drop.dropped())
    {
        sc.cleanup();
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged, "A's completion frame was never dropped");
    }
    bool green = tailAt.has_value() && fires.empty();
    std::string why;
    green = slotPasses({{"A", "W1"}})(sc, why) && green;
    (void)sc.recordRestart("A");
    green = green && sc.completed("A") && sc.completed("W1") && sc.completed("W2");
    const auto mo = sc.verify({"A"},
                              green,
                              tailAt ? std::map<std::string, Clock::time_point>{{"A", *tailAt}} :
                                       std::map<std::string, Clock::time_point>{});
    detail += " " + why + " MO+RO=" + mo.str();
    EXPECT_TRUE(sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinSibling)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinSibling___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinSibling";
    // Two files of one URL in one class (one slot); W1 waits on another URL of the class.
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB, 0),
                  restoredRole("A2", SizeRole::Big, 40 * kMiB, 0),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'R', 'R', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.extra = [](StallScenario& sc2, std::string& why)
    {
        const RoleFile a = sc2.file("A");
        long long maxEpisode = 0;
        for (const auto& l: sc2.echo().lines(kL2Marker, sc2.releasedAt()))
        {
            if (lineField(l.text, "urlh") == a.urlh)
            {
                maxEpisode =
                    std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
            }
        }
        why += "maxEpisode=" + std::to_string(maxEpisode) + " ";
        const bool both = sc2.completed("A") && sc2.completed("A2");
        std::string mq;
        const bool pass = slotPasses({{"A", "W1"}})(sc2, mq);
        why += mq;
        return maxEpisode <= 1 && both && pass;
    };
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinZwWin_Seam_Sibling)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinZwWin_Seam_Sibling___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinZwWin_Seam_Sibling";
    // A blocks inside its send; A2 (same URL, same class) is barred while A's fire is pending,
    // so when A gives its turn away (reason=turn sendStuck=1, the send-stuck window
    // hooked to 60 s; 0 L7)
    // the turn goes to W1 (another URL).
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB, 0),
                  restoredRole("A2", SizeRole::Big, 16 * kMiB, 0),
                  restoredRole("W1", SizeRole::Big, 16 * kMiB)};
    spec.silences = {blockSilence("A", 0, ArmAt::FirstCredit)};
    spec.expect = {'-', 'R', '-', 'G'};
    ScopedSendStuckWindow stuckWindow(kZwStuckHookDs);
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // A2's admission before W1's (both after A's turn release) is the sibling taking the barred
    // URL's turn.
    const auto a2BeforeW1 = [&sc]()
    {
        const auto a2 = admittedAt(sc, "A2");
        return a2 && *a2 < admittedAt(sc, "W1").value_or((Clock::time_point::max)());
    };
    const bool ok = runZeroWindowCell(sc, {"A"}, {{"A", "W1"}}, ScopedSendStuckWindow::available());
    EXPECT_FALSE(a2BeforeW1()) << "the barred same-URL sibling took the turn before W1";
    EXPECT_TRUE(ok);
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinCap)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinCap___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinCap";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  freshRole("F1", SizeRole::Big, 64 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'-', '-', '-', 'G'};
    // 2 MiB/s in-app cap; F1 is the live sibling.
    spec.capBps = 2 * static_cast<long long>(kMiB);
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    StdOpts o;
    o.targets = {"A"};
    o.finishMs = 150000;
    // MF uses the L2 w (w_pin), never the capped first-ack window (25 s).
    EXPECT_TRUE(runStandardCell(sc, o));
    sc.api().setMaxUploadSpeed(-1);
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SThrottle)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SThrottle___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto clearEventHook = ::mega::makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.wsUploadServerEventHook.reset();
        });
    ScenarioSpec spec;
    spec.cell = "SThrottle";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    const long long throttleMs = 3 * ackStallW0Ms();
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // Event 6 (throttle) for 3 w on A's next ack, then the stall.
    ::mega::globalMegaTestHooks.wsUploadServerEventHook.configure(
        ::mega::WsUploadServerEventAction::Modify,
        1,
        6,
        sc.file("A").fileno,
        static_cast<m_off_t>(throttleMs));
    const auto throttledFrom = Clock::now();
    StdOpts o;
    o.targets = {"A"};
    o.extra = [throttledFrom, throttleMs](StallScenario& sc2, std::string& why)
    {
        const auto fires = sc2.firesOn("A");
        const long long firstMs = fires.empty() ? -1 : msBetween(throttledFrom, fires.front().t);
        why += "firstFireAfterThrottleMs=" + std::to_string(firstMs) + " ";
        return !fires.empty() && firstMs >= throttleMs - 1000;
    };
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SDistress)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SDistress___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SDistress";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    spec.silences = {capSilence("A", kCap4M)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // A forced pool refresh while A is silent must not delay the fire by more than 1 s.
    (void)sc.waitFor(
        [&sc]()
        {
            return sc.seamEngaged("A");
        },
        60000);
    std::this_thread::sleep_for(Ms(ackStallW0Ms() / 2));
    const bool refreshed = forceRefreshPools(sc.api(), 10);
    StdOpts o;
    o.targets = {"A"};
    o.extra = [refreshed](StallScenario& sc2, std::string& why)
    {
        const auto fires = sc2.firesOn("A");
        if (fires.empty())
        {
            return false;
        }
        const auto fc =
            checkFire(fires.front(), sc2.e1(), sc2.events(), sc2.echo(), sc2.releasedAt(), true);
        const long long delay = fc.tRefToFireMs - fc.wMs;
        why += "refreshed=" + std::string(refreshed ? "1" : "0") +
               " fireDelayMs=" + std::to_string(delay) + " ";
        return delay <= 1000 + 600;
    };
    EXPECT_TRUE(runStandardCell(sc, o));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SIntCont)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SIntCont___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    // A continuous hold (no credit ever again): invalidation after exactly 3 episodes; RO.
    auto spec = foreverReal("SIntCont", 2, holdBothGreenArm());
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runForeverCell(sc, 2));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SIntNoprog)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SIntNoprog___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SIntNoprog";
    spec.roles = {restoredRole("A", SizeRole::Big, 48 * kMiB),
                  restoredRole("B", SizeRole::Big, 16 * kMiB)};
    SilenceSpec sw;
    sw.target = "A";
    sw.kind = Silence::RecvSwallow;
    sw.healOnFire = false;
    sw.at = ArmAt::FirstCredit;
    spec.silences = {sw};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runNoProgressCell(sc));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SInt_Ci)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SInt_Ci___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    const bool longProfile = envStr("R6775_SINT_PROFILE") == "long";
    ScenarioSpec spec;
    spec.cell = "SInt_Ci";
    // 512 MiB: the MAC fold engages within the session.
    spec.roles = {restoredRole("A", SizeRole::Big, 512 * kMiB)};
    spec.silences = {poolRateGated(relaySilence("A", holdBothGreenArm(), /*healOnFire=*/false))};
    spec.useRelay = true;
    spec.expect = {'R', 'R', '-', 'G'};
    // CI: hold 12 s / resume 20 s x 8; long (45 s window): hold 100 s / resume 60 s for 30 min.
    const int holds = longProfile ? 11 : 8;
    const long long holdMs = longProfile ? 100000 : 12000;
    const long long resumeMs = longProfile ? 60000 : 20000;
    // Deterministic staging (A-r67c): the pool-rate gate at 2 MB/s, the resumes at a cap the file
    // outlasts (the holds uncapped; lifted after the last hold).
    spec.gateCapBps = kGateCapBps;
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runIntermittentRelayCell(sc,
                                         holds,
                                         holdMs,
                                         resumeMs,
                                         sintResumeCapBps(512 * kMiB, holds, resumeMs)));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SQuitA_RealHoldBoth)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SQuitA_RealHoldBoth___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = foreverReal("SQuitA_RealHoldBoth", 2, holdBothGreenArm());
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runQuitCell(sc, QuitAt::MidStall));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SQuitA_RealStallUp)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SQuitA_RealStallUp___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifdef _WIN32
    if (!::mega::test::wsupload::kHasSdk6515Pin)
    {
        GTEST_SKIP() << "needs the SDK-6515 pin";
    }
#endif
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = foreverReal("SQuitA_RealStallUp", 2, relayArm(::sdk_test::RelayMode::StallUp));
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runQuitCell(sc, QuitAt::MidStall));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SQuitB)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SQuitB___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = pin1gReal("SQuitB", 2);
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runQuitCell(sc, QuitAt::InReHandshake));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SQuitC)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SQuitC___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    auto spec = foreverReal("SQuitC", 2, holdBothGreenArm());
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runQuitCell(sc, QuitAt::AtInvalidation));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SClassVsPinned)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SClassVsPinned___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_CELLSB_REQUIRE_EXTENDED();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SClassVsPinned";
    spec.roles = {restoredRole("P", SizeRole::Big, 512 * kMiB),
                  freshRole("F", SizeRole::Big, 128 * kMiB)};
    spec.silences = {capSilence("F", kCap4M, true, ArmAt::Bound)};
    spec.expect = {'G', 'G', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runClassVsPinnedCell(sc));
#endif
}

// =============================================================================================
// Manager freezes, the turn limit of an admitted restored upload, the honour race
// =============================================================================================

#ifndef NDEBUG
namespace
{

// Holds the WS manager for holdMs once per request: inside its unlocked curl poll
// (onWsManagerPoll: a process freeze as the manager sees it) or inside checkPools with
// uploadMutex held (onWsPoolFreshnessAgeDs: a starved manager, the workers blocked on the lock).
class ScopedManagerHold
{
public:
    enum class Where
    {
        Poll,
        CheckPools,
    };

    ScopedManagerHold(const Where where, const long long holdMs):
        mWhere(where),
        mState(std::make_shared<State>())
    {
        mState->holdMs = holdMs;
        auto st = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        if (where == Where::Poll)
        {
            ::mega::globalMegaTestHooks.onWsManagerPoll = [st]()
            {
                hold(*st);
            };
        }
        else
        {
            ::mega::globalMegaTestHooks.onWsPoolFreshnessAgeDs = [st](const void*, ::mega::dstime&)
            {
                hold(*st);
            };
        }
    }

    ~ScopedManagerHold()
    {
        {
            std::lock_guard<std::mutex> lk(mState->mutex);
            mState->stop = true;
        }
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        if (mWhere == Where::Poll)
        {
            ::mega::globalMegaTestHooks.onWsManagerPoll = nullptr;
        }
        else
        {
            ::mega::globalMegaTestHooks.onWsPoolFreshnessAgeDs = nullptr;
        }
    }

    ScopedManagerHold(const ScopedManagerHold&) = delete;
    ScopedManagerHold& operator=(const ScopedManagerHold&) = delete;

    // Requests one hold and waits until it ended: its [start, end], or empty after timeoutMs.
    std::optional<std::pair<Clock::time_point, Clock::time_point>>
        holdOnce(const long long timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mState->mutex);
        const std::size_t n = mState->done.size();
        mState->pending = true;
        if (!mState->cv.wait_for(lk,
                                 Ms(timeoutMs),
                                 [this, n]()
                                 {
                                     return mState->done.size() > n;
                                 }))
        {
            mState->pending = false;
            return std::nullopt;
        }
        return mState->done.back();
    }

    // The length of the holds requested from now on.
    void setHoldMs(const long long ms)
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->holdMs = ms;
    }

    // Ends a hold in progress and refuses later ones.
    void stop()
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->stop = true;
    }

private:
    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool pending = false;
        bool stop = false;
        long long holdMs = 0;
        std::vector<std::pair<Clock::time_point, Clock::time_point>> done;
    };

    static void hold(State& st)
    {
        long long lengthMs = 0;
        {
            std::lock_guard<std::mutex> lk(st.mutex);
            if (!st.pending || st.stop)
            {
                return;
            }
            st.pending = false;
            lengthMs = st.holdMs;
        }
        const auto t0 = Clock::now();
        while (msSince(t0) < lengthMs)
        {
            {
                std::lock_guard<std::mutex> lk(st.mutex);
                if (st.stop)
                {
                    break;
                }
            }
            std::this_thread::sleep_for(Ms(50));
        }
        {
            std::lock_guard<std::mutex> lk(st.mutex);
            st.done.emplace_back(t0, Clock::now());
        }
        st.cv.notify_all();
    }

    Where mWhere;
    std::shared_ptr<State> mState;
};

// L2 lines of `urlh` since `since`.
std::vector<ScopedWsCellLogEcho::KeygenLine> l2LinesOf(StallScenario& sc,
                                                       const std::string& urlh,
                                                       const Clock::time_point since)
{
    std::vector<ScopedWsCellLogEcho::KeygenLine> out;
    for (const auto& l: sc.echo().lines(kL2Marker, since))
    {
        if (lineField(l.text, "urlh") == urlh)
        {
            out.push_back(l);
        }
    }
    return out;
}

// Lines containing `marker` and "urlh=<urlh>" since `since`.
std::size_t urlhLines(StallScenario& sc,
                      const char* marker,
                      const std::string& urlh,
                      const Clock::time_point since)
{
    return countLines(sc.echo(), marker, since, "urlh=" + urlh);
}

// SPinFreeze_Seam, SPinFreeze_ManagerHeld_Seam: A (C = 3) is frozen at its pool-rate gate: SendCap
// 0 and RecvSwallow on its URL (SilenceSpec::swallowRecv), so after the arm A sends no byte and
// reads no frame (no credit, no inbound stamp, no distress handling): its rate is constant, its
// bytes in flight change only by the chunks its worker still stages (waited out below) and when the
// cell's own fires requeue them, and its stall clock runs from its last stamp before the arm or
// from a reconnect's open. W0 = 10 s; three manager holds.
// Each hold is sized right before it (setHoldMs). A's worker still stages chunks after the arm and
// staged bytes count in Bout, so the cell first waits until A's bytes in flight (E1 Bout) are
// unchanged for >= 1 s (<= 10 s, else INVALID_STAGING), then takes the window E1 publishes in that
// settled sample, adds a headroom of one maximum chunk more per open connection
// (2 x C x 1 MiB / Rp) and the due time (quietSince from A's newest open + w + headroom): it lasts
// max(15 s, due - now + 3 s), so every fire due in a hold falls inside it. The next hold starts on
// the product's events, not after a sleep: an L2 on A after the hold's end (<= w + 5 s), every
// fire closed and its connection re-opened (<= 10 s), then an E1 sample with bytes in flight on
// A's pool (<= 10 s), and >= 2 s after A's last fire (a fire <= 1 s before a hold start stays
// INVALID_STAGING); the next due time is then >= W0 after the reconnect, after the hold's start.
// After the last hold the cell waits the same way (fires closed and re-opened, then >= 4 s after
// A's last fire, the observation time every resume had with the fixed 4 s gap) before it reads
// the L2 lines, L3, the invalidations and L7; with an episode-3 L2 and no L3 yet it waits <= 2 s
// for the L3 line (queued one manager pass after the fire). The waits are printed (resumeL2Ms,
// gapReopen/inFlight/afterFireMs, lastResumeReopen/afterFireMs, l3WaitMs; -1: timed out).
// Poll holds (SPinFreeze_Seam, a process freeze as the manager sees it): three freeze lines
// (gapDs >= 150);
// after each resume >= 1 L2 on A with afterFreeze=1 and episode=0; 0 L3, 0 invalidations, 0 L7;
// then A is healed and completes (MP), MO. RED (a2-R6-5, the freeze term removed): an L3
// (FREEZE_COUNTED).
// CheckPools holds (SPinFreeze_ManagerHeld_Seam, a starved manager with uploadMutex held, never
// healed): 0 freeze lines; every L2 on A afterFreeze=0; 0 L7; the episodes reach 3; one L3 and one
// invalidation; A restarts on another URL and completes; MO+RO. No RED arm (the same on a2 and
// a2-R6-5). The hold stays >= 15 s although the release grace floor is 10 s: below kPollFreezeDs
// (10 s) "0 freeze lines" would hold for any detector. 0 L7 holds by the schedule: each hold starts
// once the fires of the previous resume were closed and their connections re-opened, so no fire is
// pending across a hold and the release never sees one older than its grace (validity: a fire on
// A <= 1 s before a hold start is INVALID_STAGING). Printed, not gated: l2WithinWOfHoldEnd (the L2
// lines on A within w of each hold's end).
// Validity: the gate armed A and the seam engaged (CELLSB_REQUIRE_VALID); the three holds ran (else
// NOT_ENGAGED); no fire on A before the first hold, and every hold at most 150 s (a longer one
// needs a pool rate below about 130 kB/s (the hold is 2 x (Bout + C x 1 MiB) / Rp + 3 s; 6.4 MB in
// flight, C = 3), no CI link) (else INVALID_STAGING); the freeze held (else INVALID_STAGING, the
// backstop freezeBreach: unreachable while the freeze holds): no credit of A after hold 1's settled
// sample (the one the hold was sized from; anything earlier is in the Bout and the rate the hold
// used), no stamp that two samples prove newer than the same connection's stamp in that sample on
// a connection whose open stamp did not move, and no connection opened since that reads a frame
// (inbound >= 2 ds after its own open in two consecutive samples); the window ends at the heal
// (Poll), the end of the holds (CheckPools) or A's first L3 or invalidation. CheckPools: A's URL is
// not invalidated before the end of the holds (else INVALID_STAGING). armToHoldMs and wHold1Ms are
// printed.
// Poll holds: a frame inside hold i restarts A's stall clock; when its fire then falls due after
// hold i + 1 starts, resume i is not judged (deferred, D@ in neutralFiresPerResume) and that fire
// is judged at resume i + 1 (with the freeze this counts 0). Each resume is judged with the window
// its L2 lines logged (w=), else the hold's window. Green needs every resume neutral or deferred,
// >= 2 neutral, and no L2 on A with episode > 0 (maxEpisode == 0).
bool runManagerFreezeCell(StallScenario& sc, ScopedManagerHold& holds, const bool checkPoolsHolds)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&sc]()
        {
            return sc.armedAt("A").has_value() || sc.gateFailed("A");
        },
        kPoolRateGateTimeoutMs + 15000);
    if (!sc.armedAt("A"))
    {
        CELLSB_REQUIRE_VALID(sc, "A");
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged, "A was never armed");
        return false;
    }
    const auto armAt = *sc.armedAt("A");
    constexpr long long kHoldMinMs = 15000;
    constexpr long long kHoldOverDueMs = 3000;
    constexpr long long kHoldMaxMs = 150000;
    constexpr long long kGapStepMs = 10000;
    constexpr long long kAfterFireMs = 2000;
    constexpr long long kLastResumeObserveMs = 4000;
    constexpr long long kSettleMs = 1000;
    constexpr long long kSettleMaxMs = 10000;

    // A's worker still stages chunks after the SendCap-0 arm (no seam stops staging without a
    // product change; a paused file would stop it but changes what the watchdog sees), and staged
    // bytes count in Bout, so w = 2 Bout / Rp can still grow. Before each hold: wait until A's
    // bytes in flight (E1 boutBytes of its pinned pool) are unchanged for >= 1 s (<= 10 s, else
    // INVALID_STAGING), take the window of that settled sample, and add a headroom of one maximum
    // chunk (1 MiB) more per open connection of A: 2 x C x maxChunk / Rp.
    // The settle is a heuristic (two staging steps >= 1 s apart pass it). What bounds the drift is
    // that no ack is processed after the arm, so only the buffers free at the arm can still be
    // staged (at most two chunks per connection); the headroom covers one per connection. In
    // every run so far the fires' w equalled the settled w within 1 ds (r67k2 fail-fast rows).
    struct Settled
    {
        bool ok = false;
        long long ms = -1;
        std::uint64_t boutB = 0;
        long long wMs = 0;
        long long headroomMs = 0;
        std::string trail; // the Bout values seen while waiting
        Clock::time_point at; // the settled sample
    };

    const auto settle = [&sc, &a]()
    {
        Settled r;
        const auto from = Clock::now();
        std::optional<std::uint64_t> bout;
        Clock::time_point since = from;
        while (msSince(from) <= kSettleMaxMs)
        {
            const auto smp = sc.e1().last();
            const auto* p = smp && smp->t > from ? poolOfUrlh(smp->s, a.urlh, true) : nullptr;
            if (p)
            {
                if (!bout || *bout != p->boutBytes)
                {
                    bout = p->boutBytes;
                    since = smp->t;
                    r.trail += (r.trail.empty() ? "" : ",") + std::to_string(p->boutBytes);
                }
                else if (msBetween(since, smp->t) >= kSettleMs)
                {
                    r.ok = true;
                    r.at = smp->t;
                    r.ms = msSince(from);
                    r.boutB = p->boutBytes;
                    r.wMs = pinnedWindowMs(smp->s, a.urlh).value_or(ackStallW0Ms());
                    const auto conns = std::max<std::size_t>(p->openConns, p->conns.size());
                    r.headroomMs =
                        p->rpBps > 0 ?
                            std::llround(2000.0 * static_cast<double>(conns) *
                                         static_cast<double>(kWsFrameMaxBytes) / p->rpBps) :
                            0;
                    return r;
                }
            }
            std::this_thread::sleep_for(Ms(100));
        }
        return r;
    };
    // A's stall clock: its newest stamp, at least its newest open (a reconnect's clock runs from
    // the open).
    const auto quietFrom = [&sc, &a]()
    {
        Clock::time_point newestOpen = sc.releasedAt();
        for (const auto& o: sc.events().opensOf(a.urlh, sc.releasedAt()))
        {
            newestOpen = std::max(newestOpen, o.t);
        }
        return quietSince(sc, "A", newestOpen);
    };
    // Every fire on A since `start` closed, and its connection object opened again after it.
    const auto firesClosedAndReopened = [&sc, &a](const Clock::time_point start)
    {
        const auto opens = sc.events().opensOf(a.urlh, start);
        unsigned closed = 0;
        for (const auto& f: sc.firesOn("A"))
        {
            if (f.t < start)
            {
                continue;
            }
            const auto c = sc.events().closeOf(f.conn, f.t);
            if (!c || std::none_of(opens.begin(),
                                   opens.end(),
                                   [&f, &c](const ConnOpen& o)
                                   {
                                       return o.conn == f.conn && o.t >= c->t;
                                   }))
            {
                return false;
            }
            ++closed;
        }
        return closed > 0;
    };
    std::vector<std::pair<Clock::time_point, Clock::time_point>> held;
    std::vector<long long> holdW; // the window each hold was sized from
    std::vector<long long> holdLen;
    std::vector<Clock::time_point> holdDue; // the latest due time each hold had to cover
    std::vector<long long> startBeforeDue; // per hold: due - headroom - its start
    std::vector<Settled> holdSettle;
    // Per hold: A's last server frame or accepted write by its end (quietSince); a frame in a
    // hold restarts A's stall clock, so its fire after the resume is due w after that stamp.
    std::vector<Clock::time_point> quietAtEnd;
    std::string gaps; // per gap: reopenMs/inFlightMs/afterFireMs
    std::string resumeL2; // per hold: the wait for its resume's first L2 on A
    long long wNext = 0;
    long long wHold1 = -1; // the settled window of hold 1
    for (int i = 0; i < 3; ++i)
    {
        if (i > 0)
        {
            // Event-driven gap (after the resume's L2 on A, waited for below): every fire of the
            // resume closed and its connection re-opened, then a sample with A's bytes in flight
            // again; and the hold starts >= 2 s after A's last fire (the honoured fires of the
            // resume are not pending; a fire <= 1 s before a hold start is INVALID_STAGING).
            const auto start = held.back().first;
            const auto g1 = Clock::now();
            const bool reopened = sc.waitFor(
                [&firesClosedAndReopened, start]()
                {
                    return firesClosedAndReopened(start);
                },
                kGapStepMs);
            const long long reopenMs = reopened ? msSince(g1) : -1;
            const auto g2 = Clock::now();
            const bool inFlight = sc.waitFor(
                [&sc, &a, g2]()
                {
                    const auto last = sc.e1().last();
                    const auto* p =
                        last && last->t > g2 ? poolOfUrlh(last->s, a.urlh, true) : nullptr;
                    return p && p->boutBytes > 0;
                },
                kGapStepMs);
            const long long inFlightMs = inFlight ? msSince(g2) : -1;
            const auto fires = sc.firesOn("A");
            if (!fires.empty())
            {
                std::this_thread::sleep_until(fires.back().t + Ms(kAfterFireMs));
            }
            gaps += (gaps.empty() ? "" : ",") + std::to_string(reopenMs) + "/" +
                    std::to_string(inFlightMs) + "/" +
                    std::to_string(fires.empty() ? -1 : msSince(fires.back().t));
        }
        // Sized right before the hold, from the settled window: it covers the due time of A's
        // next fire + one chunk per connection more (headroom) + 3 s.
        const Settled st = settle();
        if (!st.ok)
        {
            CELLSB_REQUIRE_VALID(sc, "A");
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(
                InvalidCode::Staging,
                "A's bytes in flight did not settle before hold " + std::to_string(i + 1) +
                    " within " + std::to_string(kSettleMaxMs) + " ms: boutB=[" + st.trail + "]");
            return false;
        }
        wNext = st.wMs;
        wHold1 = wHold1 < 0 ? st.wMs : wHold1;
        const auto now = Clock::now();
        const auto due = quietFrom() + Ms(wNext + st.headroomMs);
        const long long len = std::max(kHoldMinMs, msBetween(now, due) + kHoldOverDueMs);
        if (len > kHoldMaxMs)
        {
            CELLSB_REQUIRE_VALID(sc, "A");
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                            "window too long: hold " + std::to_string(i + 1) +
                                                " needs holdMs=" + std::to_string(len) + " > " +
                                                std::to_string(kHoldMaxMs) +
                                                " (wMs=" + std::to_string(wNext) +
                                                " headroomMs=" + std::to_string(st.headroomMs) +
                                                " wHold1Ms=" + std::to_string(wHold1) + ")");
            return false;
        }
        holds.setHoldMs(len);
        const auto h = holds.holdOnce(len + 15000);
        if (!h)
        {
            holds.stop();
            break;
        }
        held.push_back(*h);
        holdW.push_back(wNext);
        holdLen.push_back(len);
        holdDue.push_back(due);
        startBeforeDue.push_back(msBetween(h->first, due) - st.headroomMs);
        holdSettle.push_back(st);
        quietAtEnd.push_back(quietSince(sc, "A", h->first));
        // The next step starts on the resume's first L2 on A (<= w + 5 s).
        const auto g0 = Clock::now();
        const bool l2 = sc.waitFor(
            [&sc, &a, end = h->second]()
            {
                return !l2LinesOf(sc, a.urlh, end).empty();
            },
            wNext + 5000);
        resumeL2 += (resumeL2.empty() ? "" : ",") + std::to_string(l2 ? msSince(g0) : -1);
    }
    // The last resume is observed as long as every resume was at 8572b075d4 (4 s after its hold):
    // its fires closed and re-opened (<= 10 s), then >= 4 s after A's last fire, before the L2
    // lines, L3, the invalidations and L7 are read.
    std::string lastResume = "-";
    if (held.size() == 3)
    {
        const auto g1 = Clock::now();
        const bool reopened = sc.waitFor(
            [&sc, &a, &firesClosedAndReopened, start = held.back().first]()
            {
                return firesClosedAndReopened(start) ||
                       !sc.events().invalidationsOf(a.urlh).empty();
            },
            kGapStepMs);
        const bool invalidated = !sc.events().invalidationsOf(a.urlh).empty();
        const long long reopenMs = reopened ? msSince(g1) : -1;
        const auto fires = sc.firesOn("A");
        if (!fires.empty())
        {
            std::this_thread::sleep_until(fires.back().t + Ms(kLastResumeObserveMs));
        }
        lastResume = (invalidated ? std::string("inv") : std::to_string(reopenMs)) + "/" +
                     std::to_string(fires.empty() ? -1 : msSince(fires.back().t));
    }
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    if (held.size() < 3)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "the manager holds ran " + std::to_string(held.size()) +
                                            " of 3 times");
        return false;
    }
    unsigned firesBeforeHold = 0;
    for (const auto& f: sc.firesOn("A"))
    {
        firesBeforeHold += f.t < held.front().first ? 1u : 0u;
    }
    // Printed only: the rule is "no fire before the first hold" (firesBeforeHold).
    const long long armToHoldMs = msBetween(armAt, held.front().first);
    // coverMs: from the latest due time (w + headroom after A's quiet stamp) to the hold's end.
    std::string holdsText;
    std::string settleText;
    std::string dueText;
    for (std::size_t i = 0; i < held.size(); ++i)
    {
        dueText += (dueText.empty() ? "" : ",") + std::to_string(startBeforeDue[i]);
        holdsText += (holdsText.empty() ? "" : ",") + std::to_string(holdLen[i]) + "/" +
                     std::to_string(holdW[i]) + "/" +
                     std::to_string(msBetween(holdDue[i], held[i].second));
        settleText += (settleText.empty() ? "" : ",") + std::to_string(holdSettle[i].ms) + "/" +
                      std::to_string(holdSettle[i].boutB) + "/" +
                      std::to_string(holdSettle[i].headroomMs);
    }
    const std::string schedule =
        "holdMs/wMs/coverMs=[" + holdsText + "] settleMs/boutSettledB/headroomMs=[" + settleText +
        "] resumeL2Ms=[" + resumeL2 + "] gapReopen/inFlight/afterFireMs=[" + gaps +
        "] lastResumeReopen/afterFireMs=[" + lastResume + "]" + " startBeforeDueMs=[" + dueText +
        "]";
    if (firesBeforeHold > 0)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "armToHoldMs=" + std::to_string(armToHoldMs) +
                                            " firesBeforeHold=" + std::to_string(firesBeforeHold) +
                                            " wHold1Ms=" + std::to_string(wHold1) + " " + schedule);
        return false;
    }
    // A connection of A that re-opened after hold i - 1 and fired before hold i started, with its
    // window elapsed since that open (2 ds of stamp granularity): the hold was requested after
    // A's next due time, so the schedule failed, not the product. A fire earlier than its window
    // is not excused here; it stays in the verdict.
    for (std::size_t i = 1; i < held.size(); ++i)
    {
        for (const auto& f: sc.firesOn("A"))
        {
            if (f.t <= held[i - 1].second || f.t >= held[i].first)
            {
                continue;
            }
            std::optional<Clock::time_point> reopenedAt;
            for (const auto& o: sc.events().opensOf(a.urlh, held[i - 1].second, f.t))
            {
                if (o.conn == f.conn)
                {
                    reopenedAt = o.t;
                }
            }
            std::optional<long long> w; // the window (ds) the product logged for this fire
            if (const auto l2OfFire = findL2(sc.echo(), f, sc.releasedAt()))
            {
                w = lineFieldInt(l2OfFire->text, "w");
            }
            if (reopenedAt && w && msBetween(*reopenedAt, f.t) + 200 >= *w * 100)
            {
                sc.cleanup();
                ADD_FAILURE() << invalidMessage(
                    InvalidCode::Staging,
                    "hold " + std::to_string(i + 1) + " started after A's next due time: a " +
                        "connection re-opened " +
                        std::to_string(msBetween(held[i - 1].second, *reopenedAt)) +
                        " ms after hold " + std::to_string(i) + " fired " +
                        std::to_string(msBetween(*reopenedAt, f.t)) +
                        " ms later (w=" + std::to_string(*w * 100) + " ms), " +
                        std::to_string(msBetween(f.t, held[i].first)) +
                        " ms before the hold started " + schedule);
                return false;
            }
        }
    }
    // The freeze backstop, from hold 1's sizing to `until`:
    //  (freezeBreach, WsRestoreCellsB.h; "hold 1's sizing" is its settled sample)
    //  - no credit of A after that sample (anything credited earlier is in the Bout and the rate
    //    the hold was sized from);
    //  - no inbound stamp that two samples prove newer (stampLower) than the same connection's
    //    stamp in that sample (stampUpper), on a connection whose open stamp did not move;
    //  - no connection opened since (every one re-opens at resume 1) whose inbound stamp is >= 2 ds
    //    newer than its own open seed in two consecutive samples.
    //  The samples' brackets make a late sampler widen the interval, never flag. The credit term
    //  alone would miss a non-ack frame (a server event), which stamps without crediting.
    // The window ends at the heal (Poll) or the end of the holds (CheckPools), or earlier where A's
    // frozen URL is abandoned: A's first L3 line (logged under uploadMutex when the invalidation is
    // queued, before the drain runs it and before A can be restarted anywhere: same thread,
    // program order) or A's first invalidation event, whichever is first. A credit carries only the
    // fileno (onWsConfirmedMacsQueuedForTesting), so credits of A restarted on another URL cannot
    // be told apart by URL; they all come after that point. On a2 the Poll cell has no
    // invalidation (the window is unchanged) and the CheckPools cell's comes after its holds (else
    // INVALID_STAGING below); on a2-R6-5 the Poll cell's freeze counts as episodes and A restarts
    // on a fresh URL after its L3.
    // Where A's frozen URL stops being the target: `until`, or earlier A's first L3 line or
    // invalidation (from there A legitimately restarts and credits elsewhere).
    const auto frozenUrlEnd = [&sc, &a, armAt](Clock::time_point until)
    {
        std::string end = "until";
        for (const auto& l: sc.echo().lines(kL3Marker, armAt))
        {
            if (lineField(l.text, "urlh") == a.urlh && l.when < until)
            {
                until = l.when;
                end = "L3";
            }
        }
        for (const auto& e: sc.events().invalidationsOf(a.urlh))
        {
            if (e.t >= armAt && e.t < until)
            {
                until = e.t;
                end = "invalidation";
            }
        }
        return std::make_pair(until, end);
    };
    const auto freezeBroken = [&sc, &a, &holdSettle, &frozenUrlEnd](
                                  const Clock::time_point requested) -> std::optional<std::string>
    {
        const auto window = frozenUrlEnd(requested);
        const Clock::time_point until = window.first;
        const Settled& ref = holdSettle.front();
        const FreezeBreach b = freezeBreach(sc.e1().samples(),
                                            a.urlh,
                                            ref.at,
                                            until,
                                            sc.events().creditTimesOf(a.fileno));
        const std::size_t credits = b.credits;
        const unsigned stamps = b.stamps;
        if (!b.abstained.empty())
        {
            printLine("[R6775_BACKSTOP] cell=" + sc.spec().cell +
                      " stamp term abstained: " + b.abstained);
        }
        if (credits == 0 && stamps == 0)
        {
            return std::nullopt;
        }
        return "A credited or read a frame after hold 1 was sized: credits=" +
               std::to_string(credits) + " inboundStamps=" + std::to_string(stamps) +
               " windowEnd=" + window.second + "@" + std::to_string(msBetween(ref.at, until)) +
               "ms";
    };
    const auto frozenOrInvalid = [&sc, &freezeBroken, &schedule](const Clock::time_point until)
    {
        if (const auto why = freezeBroken(until))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::Staging, *why + " " + schedule);
            return false;
        }
        return true;
    };
    // Freeze lines and the L2 lines of A after each resume.
    const auto freezes = sc.echo().lines(kFreezeMarker, armAt);
    long long minGapDs = -1;
    for (const auto& l: freezes)
    {
        const long long g = lineFieldInt(l.text, "gapDs").value_or(-1);
        minGapDs = minGapDs < 0 ? g : std::min(minGapDs, g);
    }
    const auto l2 = l2LinesOf(sc, a.urlh, sc.releasedAt());
    std::string perResume;
    unsigned resumesWithNeutralFire = 0;
    unsigned deferredResumes = 0;
    unsigned afterFreezeFires = 0;
    long long maxEpisode = 0;
    for (const auto& l: l2)
    {
        afterFreezeFires += lineFieldInt(l.text, "afterFreeze").value_or(0) == 1 ? 1u : 0u;
        maxEpisode = std::max<long long>(maxEpisode, lineFieldInt(l.text, "episode").value_or(0));
    }
    std::string wL2;
    for (std::size_t i = 0; i < held.size(); ++i)
    {
        const auto& [start, end] = held[i];
        // The window of this resume: the w its L2 lines logged, else the hold's.
        long long wResume = holdW[i];
        const auto nextStart = i + 1 < held.size() ? held[i + 1].first : Clock::now();
        for (const auto& l: l2)
        {
            if (l.when >= end && l.when < nextStart)
            {
                if (const auto w = lineFieldInt(l.text, "w"))
                {
                    wResume = *w * 100;
                    break;
                }
            }
        }
        std::string wFires;
        for (const auto& l: l2)
        {
            if (l.when >= end && l.when < nextStart)
            {
                const auto w = lineFieldInt(l.text, "w");
                wFires += (wFires.empty() ? "" : "|") + (w ? std::to_string(*w * 100) : "-");
            }
        }
        wL2 += (wL2.empty() ? "" : ",") + std::to_string(wResume) + ":" +
               (wFires.empty() ? std::string("-") : wFires);
        const auto due = std::max(end, quietAtEnd[i] + Ms(wResume)) + Ms(5000);
        if (i + 1 < held.size() && quietAtEnd[i] + Ms(wResume) >= held[i + 1].first)
        {
            // A frame inside hold i put the fire after the next hold's start: judged there.
            ++deferredResumes;
            perResume += (perResume.empty() ? "D@" : ",D@") + std::to_string(msBetween(end, due));
            continue;
        }
        unsigned neutral = 0;
        for (const auto& l: l2)
        {
            if (l.when >= end && l.when <= due &&
                lineFieldInt(l.text, "afterFreeze").value_or(0) == 1 &&
                lineFieldInt(l.text, "episode").value_or(-1) == 0)
            {
                ++neutral;
            }
        }
        resumesWithNeutralFire += neutral > 0 ? 1u : 0u;
        perResume += (perResume.empty() ? "" : ",") + std::to_string(neutral) + "@" +
                     std::to_string(msBetween(end, due));
        (void)start;
    }
    std::string detail =
        "holds=" + std::to_string(held.size()) + " armToHoldMs=" + std::to_string(armToHoldMs) +
        " wHold1Ms=" + std::to_string(wHold1) + " freezeLines=" + std::to_string(freezes.size()) +
        " minGapDs=" + std::to_string(minGapDs) + " L2=" + std::to_string(l2.size()) +
        " afterFreeze1=" + std::to_string(afterFreezeFires) + " neutralFiresPerResume=[" +
        perResume + "] maxEpisode=" + std::to_string(maxEpisode) + " " +
        serverFramesText(sc, "A", armAt);
    detail += " " + schedule + " wResumeMs=[" + wL2 +
              "] deferredResumes=" + std::to_string(deferredResumes);
    if (!checkPoolsHolds)
    {
        // Until the heal.
        if (!frozenOrInvalid(Clock::now()))
        {
            return false;
        }
        // An episode-3 fire queues its L3 one manager pass later: wait for it (<= 2 s) so the
        // signature is named.
        long long l3WaitMs = -1;
        if (maxEpisode >= 3 && urlhLines(sc, kL3Marker, a.urlh, sc.releasedAt()) == 0)
        {
            const auto w0 = Clock::now();
            (void)sc.waitFor(
                [&sc, &a]()
                {
                    return urlhLines(sc, kL3Marker, a.urlh, sc.releasedAt()) > 0;
                },
                2000);
            l3WaitMs = msSince(w0);
        }
        const std::size_t l3 = urlhLines(sc, kL3Marker, a.urlh, sc.releasedAt());
        const auto inv = sc.events().invalidationsOf(a.urlh);
        const auto l7 = l7Lines(sc, a.urlh, sc.releasedAt(), Clock::now());
        detail += " L3=" + std::to_string(l3) + " invalidations=" + std::to_string(inv.size()) +
                  " L7=" + std::to_string(l7.size()) + " l3WaitMs=" + std::to_string(l3WaitMs);
        if (l3 > 0)
        {
            sc.heal("A");
            return sc.report(Outcome::Red, "signature=FREEZE_COUNTED " + detail);
        }
        const auto healAt = Clock::now();
        sc.heal("A");
        const bool mp = sc.waitFor(
            [&sc, &a, healAt]()
            {
                const auto lc = sc.events().lastCredit(a.fileno);
                return lc && *lc > healAt;
            },
            15000);
        const bool done = waitAllFinished(sc, 120000) && sc.completed("A");
        const auto mo = sc.verify({}, /*requireAll=*/done);
        detail += std::string(" MP=") + (mp ? "ok" : "FAIL") + " completed=" + (done ? "1" : "0") +
                  " MO=" + mo.str() + " wallMs=" + std::to_string(msSince(t0));
        const bool green = freezes.size() == 3 && minGapDs >= 150 && maxEpisode == 0 &&
                           resumesWithNeutralFire + deferredResumes == 3 &&
                           resumesWithNeutralFire >= 2 && inv.empty() && l7.empty() && mp && done &&
                           mo.ok;
        return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
    }
    // CheckPools holds: no fire pending when a hold started (see above), never healed; the
    // episodes run to the invalidation and the restart.
    // Until the end of the holds (after the third resume A is invalidated and restarts elsewhere).
    if (!frozenOrInvalid(held.back().second))
    {
        return false;
    }
    if (const auto e = frozenUrlEnd(held.back().second); e.second != "until")
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "A's URL was invalidated before the holds ended (" +
                                            e.second + " " +
                                            std::to_string(msBetween(e.first, held.back().second)) +
                                            " ms before the end of hold 3) " + schedule);
        return false;
    }
    std::string l2NearEnd;
    for (std::size_t i = 0; i < held.size(); ++i)
    {
        const auto end = held[i].second;
        unsigned n = 0;
        for (const auto& l: l2)
        {
            n += l.when >= end && l.when <= end + Ms(holdW[i]) ? 1u : 0u;
        }
        l2NearEnd += (l2NearEnd.empty() ? "" : ",") + std::to_string(n);
    }
    detail += " l2WithinWOfHoldEnd=[" + l2NearEnd + "]";
    unsigned firesIntoHold = 0;
    for (const auto& f: sc.firesOn("A"))
    {
        for (const auto& h: held)
        {
            firesIntoHold += f.t <= h.first && f.t >= h.first - Ms(1000) ? 1u : 0u;
        }
    }
    if (firesIntoHold > 0)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "a fire on A <= 1 s before a hold started: " + detail);
        return false;
    }
    const auto episodesFrom = Clock::now();
    const AnchorFn fromHoldsEnd = [episodesFrom](const std::string&)
    {
        return episodesFrom;
    };
    (void)waitQuietShifted(
        sc,
        {"A"},
        fromHoldsEnd,
        [&sc, &a]()
        {
            return !sc.events().invalidationsOf(a.urlh).empty();
        },
        3 * (ackStallW0Ms() + 25000) + 60000);
    detail += " " + serverFramesText(sc, "A", episodesFrom);
    const auto inv = sc.events().invalidationsOf(a.urlh);
    const std::size_t l3 = urlhLines(sc, kL3Marker, a.urlh, sc.releasedAt());
    long long episodes = 0;
    unsigned afterFreeze1 = 0;
    for (const auto& l: l2LinesOf(sc, a.urlh, sc.releasedAt()))
    {
        episodes = std::max<long long>(episodes, lineFieldInt(l.text, "episode").value_or(0));
        afterFreeze1 += lineFieldInt(l.text, "afterFreeze").value_or(0) == 1 ? 1u : 0u;
    }
    const bool done = waitAllFinished(sc, 120000) && sc.completed("A");
    const auto afterAt = sc.recordRestart("A");
    std::map<std::string, Clock::time_point> restartAt;
    if (!inv.empty())
    {
        restartAt["A"] = inv.front().t;
    }
    const auto mo = sc.verify({"A"}, /*requireAll=*/done, restartAt);
    const auto l7 = l7Lines(sc, a.urlh, sc.releasedAt(), Clock::now());
    detail +=
        " episodes=" + std::to_string(episodes) +
        " L2afterFreeze1=" + std::to_string(afterFreeze1) + " L7=" + std::to_string(l7.size()) +
        " L3=" + std::to_string(l3) + " invalidations=" + std::to_string(inv.size()) +
        " restartOnOtherUrl=" + (afterAt ? "yes" : "no") + " completed=" + (done ? "1" : "0") +
        " MO+RO=" + mo.str() + " wallMs=" + std::to_string(msSince(t0));
    const bool green = freezes.empty() && afterFreeze1 == 0 && l7.empty() && episodes == 3 &&
                       l3 == 1 && inv.size() == 1 && afterAt.has_value() && done && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

ScenarioSpec freezeSpec(const std::string& cell)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = 3;
    spec.roles = {restoredRole("A", SizeRole::Big, 96 * kMiB)};
    // Frozen at the gate: no byte out (SendCap 0) and no frame in (RecvSwallow).
    SilenceSpec freeze = capSilence("A", 0, /*healOnFire=*/false);
    freeze.swallowRecv = true;
    spec.silences = {poolRateGated(freeze)};
    spec.gateCapBps = kGateCapBps;
    spec.expect = {'-', '-', '-', 'G'};
    return spec;
}

#ifdef __linux__
// Stops this process from a forked helper: `count` SIGSTOPs of stopMs, gapMs apart, the first
// after firstMs. The helper calls only async-signal-safe functions (nanosleep, kill, _exit).
class SigstopHelper
{
public:
    SigstopHelper(const long long firstMs,
                  const long long stopMs,
                  const long long gapMs,
                  const int count):
        mFirstMs(firstMs),
        mStopMs(stopMs),
        mGapMs(gapMs),
        mCount(count)
    {}

    ~SigstopHelper()
    {
        join();
    }

    SigstopHelper(const SigstopHelper&) = delete;
    SigstopHelper& operator=(const SigstopHelper&) = delete;

    bool start()
    {
        const pid_t parent = getpid();
        const long long firstMs = mFirstMs;
        const long long stopMs = mStopMs;
        const long long gapMs = mGapMs;
        const int count = mCount;
        mT0 = Clock::now();
        const pid_t child = fork();
        if (child < 0)
        {
            return false;
        }
        if (child == 0)
        {
            nap(firstMs);
            for (int i = 0; i < count; ++i)
            {
                (void)kill(parent, SIGSTOP);
                nap(stopMs);
                (void)kill(parent, SIGCONT);
                if (i + 1 < count)
                {
                    nap(gapMs);
                }
            }
            _exit(0);
        }
        mPid = child;
        return true;
    }

    void join()
    {
        if (mPid > 0)
        {
            int status = 0;
            (void)waitpid(mPid, &status, 0);
            mPid = -1;
        }
    }

    // The stop windows, from the start time and the schedule.
    std::vector<std::pair<Clock::time_point, Clock::time_point>> windows() const
    {
        std::vector<std::pair<Clock::time_point, Clock::time_point>> out;
        for (int i = 0; i < mCount; ++i)
        {
            const auto s = mT0 + Ms(mFirstMs + i * (mStopMs + mGapMs));
            out.emplace_back(s, s + Ms(mStopMs));
        }
        return out;
    }

private:
    static void nap(const long long ms)
    {
        timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>((ms % 1000) * 1000000)};
        while (nanosleep(&ts, &ts) != 0)
        {}
    }

    long long mFirstMs;
    long long mStopMs;
    long long mGapMs;
    int mCount;
    pid_t mPid = -1;
    Clock::time_point mT0{};
};
#endif

// Holds the chunk reads of the first file that reads once armed (an admitted restored upload
// whose reader is stuck in a filesystem call) until unparked (at most maxParkMs per read).
class ScopedStuckReader
{
public:
    explicit ScopedStuckReader(const long long maxParkMs):
        mState(std::make_shared<State>())
    {
        mState->maxParkMs = maxParkMs;
        auto st = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadBlockingReadForTesting = [st](std::uint32_t fileno)
        {
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                if (!st->armed || st->unparked)
                {
                    return;
                }
                if (!st->target)
                {
                    st->target = fileno;
                }
                if (fileno != st->target)
                {
                    return;
                }
                ++st->parkedReads;
            }
            const auto t0 = Clock::now();
            while (msSince(t0) < st->maxParkMs)
            {
                {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    if (st->unparked)
                    {
                        break;
                    }
                }
                std::this_thread::sleep_for(Ms(50));
            }
        };
    }

    ~ScopedStuckReader()
    {
        unpark();
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadBlockingReadForTesting = nullptr;
    }

    ScopedStuckReader(const ScopedStuckReader&) = delete;
    ScopedStuckReader& operator=(const ScopedStuckReader&) = delete;

    void arm()
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->armed = true;
    }

    void unpark()
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->unparked = true;
    }

    // The parked file and how many of its reads were held.
    std::pair<std::uint32_t, unsigned> parked() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return {mState->target, mState->parkedReads};
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        bool armed = false;
        bool unparked = false;
        std::uint32_t target = 0;
        unsigned parkedReads = 0;
        long long maxParkMs = 0;
    };

    std::shared_ptr<State> mState;
};

// SPinStuckReader_Seam: A and B (big class, distinct URLs) restored; A admitted, its
// reader stuck from its first read; B waits. With the turn limit at turnMaxDs (60 s), A's slot is
// released `reason=turn noCreditS=60` 60 s (+- 1 s and a pass) of run time after A's admission;
// B is admitted <= 5 s later (MQ) and completes; at most one admitted file per class throughout;
// A logs `wait` after the release; once B completed A is admitted again; the cell unparks the
// reader and A completes; MO on both. Recorded: handshakes and OPEN connections on A's URL per
// minute while it yielded. RED (a2-turn0, the turn limit off on the same binary): B never
// admitted within 120 s (SLOT_HELD). Validity (else NOT_ENGAGED): A admitted and its reader parked
// on A's file.
bool runStuckReaderCell(StallScenario& sc, ScopedStuckReader& reader)
{
    const RoleFile a = sc.file("A");
    const RoleFile b = sc.file("B");
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&sc, &reader]()
        {
            return admittedAt(sc, "A").has_value() && reader.parked().second > 0;
        },
        60000);
    const auto aAdmit = admittedAt(sc, "A");
    const auto [parkedFileno, parkedReads] = reader.parked();
    if (!aAdmit || parkedReads == 0 || parkedFileno != a.fileno)
    {
        reader.unpark();
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        std::string("A admitted=") + (aAdmit ? "1" : "0") +
                                            " parkedReads=" + std::to_string(parkedReads) +
                                            " parkedFileno=" + std::to_string(parkedFileno) +
                                            " A.fileno=" + std::to_string(a.fileno));
        return false;
    }
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    std::optional<ScopedWsCellLogEcho::KeygenLine> rel;
    (void)sc.waitFor(
        [&]()
        {
            rel = l1Line(sc, "release", a.urlh, *aAdmit, "reason=turn");
            return rel.has_value() || admittedAt(sc, "B").has_value();
        },
        120000);
    // B's admission follows the release by a pass (tens of ms): wait for its L1 line (MQ bound
    // 5 s plus a pass) instead of reading it once at the release.
    (void)sc.waitFor(
        [&sc]()
        {
            return admittedAt(sc, "B").has_value();
        },
        rel ? 5200 : 0);
    const auto bAdmit = admittedAt(sc, "B");
    std::string detail = "parkedReads=" + std::to_string(parkedReads);
    if (!rel && !bAdmit)
    {
        reader.unpark();
        return sc.report(Outcome::Red, "signature=SLOT_HELD " + detail);
    }
    const long long releaseAfterAdmitMs = rel ? msBetween(*aAdmit, rel->when) : -1;
    const long long noCreditS = rel ? lineFieldInt(rel->text, "noCreditS").value_or(-1) : -1;
    // Both are L1 lines (one clock, log order): B's admit follows A's release.
    const bool bAfterRelease =
        rel && bAdmit && *bAdmit >= rel->when && msBetween(rel->when, *bAdmit) <= 5200;
    const bool aWaits = rel && l1Line(sc, "wait", a.urlh, rel->when).has_value();
    // While A yields: handshakes and OPEN connections on its URL per minute (recorded).
    const bool bDone = sc.waitFor(
                           [&sc]()
                           {
                               return sc.finished("B");
                           },
                           180000) &&
                       sc.completed("B");
    const auto bDoneAt = Clock::now();
    std::optional<Clock::time_point> aReadmit;
    (void)sc.waitFor(
        [&]()
        {
            if (const auto l = l1Line(sc, "admit", a.urlh, bDoneAt - Ms(1000)))
            {
                aReadmit = l->when;
                return true;
            }
            return false;
        },
        30000);
    std::string perMinute;
    if (rel)
    {
        const auto yieldEnd = aReadmit ? *aReadmit : Clock::now();
        for (auto m = rel->when; m < yieldEnd; m += std::chrono::minutes(1))
        {
            const auto mEnd = std::min(yieldEnd, m + std::chrono::minutes(1));
            unsigned maxOpen = 0;
            for (const auto& smp: sc.e1().samples())
            {
                if (smp.t >= m && smp.t < mEnd)
                {
                    if (const auto* p = poolOfUrlh(smp.s, a.urlh, true))
                    {
                        maxOpen = std::max(maxOpen, p->openConns);
                    }
                }
            }
            perMinute += (perMinute.empty() ? "" : ",") +
                         std::to_string(sc.events().handshakesTo(a.url, m, mEnd)) + "hs/" +
                         std::to_string(maxOpen) + "open";
        }
    }
    reader.unpark();
    const bool aDone = sc.waitFor(
                           [&sc]()
                           {
                               return sc.finished("A");
                           },
                           180000) &&
                       sc.completed("A");
    std::string why;
    SlotPassOpts heads;
    heads.heldReasons = {"turn"}; // A yields by the turn limit (its reader is stuck, not a send)
    const bool mq = slotPasses({{"A", "B"}}, heads)(sc, why);
    const auto last = sc.e1().last();
    const unsigned hwmAdmitted = last ? last->s.hwm.hwmAdmittedPerClass : 0u;
    const auto mo = sc.verify({}, /*requireAll=*/aDone && bDone);
    detail += " releaseAfterAdmitMs=" + std::to_string(releaseAfterAdmitMs) +
              " noCreditS=" + std::to_string(noCreditS) + " bAdmitAfterReleaseMs=" +
              (rel && bAdmit ? std::to_string(msBetween(rel->when, *bAdmit)) : std::string("-")) +
              " aWaits=" + (aWaits ? "1" : "0") + " bDone=" + (bDone ? "1" : "0") +
              " aReadmitted=" + (aReadmit ? "1" : "0") + " aDone=" + (aDone ? "1" : "0") +
              " hwmAdmittedPerClass=" + std::to_string(hwmAdmitted) + " yielded{" + perMinute +
              "} " + why + "MO=" + mo.str() + " wallMs=" + std::to_string(msSince(t0));
    // The turn rule is judged on the product's own noCreditS (60 s +- 1 s); the wall time between
    // the two L1 lines may also carry a late manager pass under load, so it is bounded by
    // the rule plus kLatePassMs.
    constexpr long long kLatePassMs = 3000;
    const bool green = rel && releaseAfterAdmitMs >= 59000 &&
                       releaseAfterAdmitMs <= 61000 + kLatePassMs && noCreditS >= 59 &&
                       noCreditS <= 61 && bAfterRelease && aWaits && bDone &&
                       aReadmit.has_value() && aDone && hwmAdmitted <= 1 && mq && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// Holds a pinned connection's worker inside the read before it acts on a force-reconnect
// (onWsHonourRead), once per request, until released by the cell (or maxParkMs).
class ScopedHonourReadPark
{
public:
    ScopedHonourReadPark():
        mState(std::make_shared<State>())
    {
        auto st = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsHonourRead = [st](const void* conn, const std::string& url)
        {
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                if (!st->pending || st->stop || url != st->url)
                {
                    return;
                }
                st->pending = false;
                st->release = false;
                st->conn = conn;
                st->parkedAt = Clock::now();
            }
            st->cv.notify_all();
            const auto t0 = Clock::now();
            while (msSince(t0) < st->maxParkMs)
            {
                {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    if (st->release || st->stop)
                    {
                        break;
                    }
                }
                std::this_thread::sleep_for(Ms(20));
            }
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->releasedAt = Clock::now();
            }
            st->cv.notify_all();
        };
    }

    ~ScopedHonourReadPark()
    {
        {
            std::lock_guard<std::mutex> lk(mState->mutex);
            mState->stop = true;
        }
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsHonourRead = nullptr;
    }

    ScopedHonourReadPark(const ScopedHonourReadPark&) = delete;
    ScopedHonourReadPark& operator=(const ScopedHonourReadPark&) = delete;

    // The next honour read on `url` parks (at most maxParkMs).
    void request(const std::string& url, const long long maxParkMs)
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->url = url;
        mState->maxParkMs = maxParkMs;
        mState->pending = true;
        mState->parkedAt.reset();
        mState->releasedAt.reset();
        mState->conn = nullptr;
    }

    // Waits until the requested park started: its start, or empty after timeoutMs.
    std::optional<Clock::time_point> waitParked(const long long timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mState->mutex);
        (void)mState->cv.wait_for(lk,
                                  Ms(timeoutMs),
                                  [this]()
                                  {
                                      return mState->parkedAt.has_value();
                                  });
        return mState->parkedAt;
    }

    void release()
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->release = true;
    }

    // Waits until the park ended: its end, or empty after timeoutMs.
    std::optional<Clock::time_point> waitReleased(const long long timeoutMs)
    {
        std::unique_lock<std::mutex> lk(mState->mutex);
        (void)mState->cv.wait_for(lk,
                                  Ms(timeoutMs),
                                  [this]()
                                  {
                                      return mState->releasedAt.has_value();
                                  });
        return mState->releasedAt;
    }

    const void* conn() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->conn;
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        std::condition_variable cv;
        bool pending = false;
        bool release = false;
        bool stop = false;
        std::string url;
        long long maxParkMs = 0;
        const void* conn = nullptr;
        std::optional<Clock::time_point> parkedAt;
        std::optional<Clock::time_point> releasedAt;
    };

    std::shared_ptr<State> mState;
};

// L2 lines on the connection `conn` in [from, to].
std::size_t l2OnConn(StallScenario& sc,
                     const void* conn,
                     const Clock::time_point from,
                     const Clock::time_point to)
{
    std::size_t n = 0;
    const std::string connText = ptrText(conn);
    for (const auto& l: sc.echo().lines(kL2Marker, from))
    {
        n += l.when <= to && lineHasConn(l.text, connText) ? 1u : 0u;
    }
    return n;
}

// Waits for a fire on `id` after `since`; empty after timeoutMs, extended by as much as a frame
// or a write on `id` restarted its stall clock after `since` (waitQuietShifted).
std::optional<Fire> nextFireOn(StallScenario& sc,
                               const std::string& id,
                               const Clock::time_point since,
                               const long long timeoutMs)
{
    std::optional<Fire> out;
    const AnchorFn fromSince = [&sc, since](const std::string& target)
    {
        const auto armed = sc.armedAt(target);
        return armed && *armed > since ? *armed : since;
    };
    (void)waitQuietShifted(
        sc,
        {id},
        fromSince,
        [&]()
        {
            for (const auto& f: sc.firesOn(id))
            {
                if (f.t > since)
                {
                    out = f;
                    return true;
                }
            }
            return false;
        },
        timeoutMs);
    return out;
}

// Re-arms A's SendCap (4 MiB per connection) once A credited after `since`; `heal`: healed at the
// fire, at the ack-stall close of the fired connection, or never (the cell heals it).
bool rearmAfterCredit(StallScenario& sc,
                      const RoleFile& a,
                      const Clock::time_point since,
                      const std::optional<HealAt> heal)
{
    const bool credited = sc.waitFor(
        [&sc, &a, since]()
        {
            const auto lc = sc.events().lastCredit(a.fileno);
            return lc && *lc > since;
        },
        30000);
    if (credited)
    {
        SilenceSpec s = capSilence("A", kCap4M, heal.has_value(), ArmAt::Manual);
        s.healAt = heal.value_or(HealAt::Fire);
        s.rateSrc = {"pool"};
        sc.arm(s);
    }
    return credited;
}

// SPinHonourRace_Seam: A (C = 1, URL U_A) is silenced
// at its pool-rate gate (SendCap 4 MiB, healed at the ack-stall close of the fired connection:
// HealAt::Close, [R6775_HEAL] at=close), W = 5 s; W1 waits in A's class; S1 and S2 (small, one URL)
// are held paused until A's first fire. Phase 2 re-arms the cap the same way. Healed at the fire,
// a worker already past its honour check would send on the healed rule and void the fire.
//  1. The honour read of A's first fire is held 1.5 s while S1 and S2 resume and complete (the
//     manager wakes): exactly one L2 on the parked connection within the park; the honour closes
//     (reason=ackstall); 0 void on a connection opened after the fire. RED (a2-R6-4, the flag
//     cleared before the read): >= 2 L2 on the parked connection within the park (REFIRE).
//  2. The worker of the next fire is held 1.5 s inside closeWS (before CLOSED is stored): exactly
//     one L2 on that connection within the hold (the flag is cleared after the close). RED
//     (a2-FB-05, the flag cleared before the close): >= 2 L2 within the hold (CLOSE_REFIRE).
//  2b. Deterministic: the next frame's send is held (BLOCK-U) G_rel + 3 s with the
//     fire inside it (sendBlocked=1), then the send returns and the honour read is held 3 s: 0 L7
//     (no release while the worker is inside a send, nor once the connection accepted bytes after
//     the fire), W1 not admitted, the fire void after the park. RED (a2-R64, the old condition):
//     an L7 (L7_AFTER_PROGRESS).
//  3. The unhonoured-fire release's proof: the honour read of the next fire is held past the
//     grace, the worker outside any send and the connection silent: exactly one L7 for U_A at the
//     fire + 10 s (+- a pass) with inSend=0, the fire sendBlocked=0; W1 is admitted after it and
//     U_A is not admitted again while the worker is held (the unhonoured mark survives the read:
//     U_A stays barred); the honour closes, or (as 2b) the fire is void by a server frame after the
//     park. The cap is not healed at this fire, only after the park, so the connection stays silent
//     whatever the worker's position when the fire lands. RED (a2-RC6, no unhonoured-fire
//     release): 0 L7, W1 not admitted (NO_RC6_RELEASE).
// Then A is healed; every file completes; MO. Validity: the gate armed A and the seam engaged
// (CELLSB_REQUIRE_VALID); each phase's fire came and its hold engaged (else NOT_ENGAGED).
bool runHonourRaceCell(StallScenario& sc, ScopedHonourReadPark& park)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::string detail;
    const auto invalid = [&sc](const InvalidCode code, const std::string& why)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(code, why);
        return false;
    };
    // Phase 1: the honour read held 1.5 s; S1 and S2 resume.
    park.request(a.url, 1500);
    const auto f1 = nextFireOn(sc, "A", sc.releasedAt(), kPoolRateGateTimeoutMs + 60000);
    if (!f1)
    {
        CELLSB_REQUIRE_VALID(sc, "A");
        return invalid(InvalidCode::NotEngaged, "no fire on A");
    }
    for (const auto& id: {"S1", "S2"})
    {
        (void)pauseByTag(sc.api(), sc.file(id).tag, false);
    }
    const auto p1 = park.waitParked(5000);
    const auto r1 = park.waitReleased(10000);
    const void* c1 = park.conn();
    if (!p1 || !r1 || c1 != f1->conn)
    {
        return invalid(InvalidCode::NotEngaged, "the honour read of A's first fire was not held");
    }
    CELLSB_REQUIRE_VALID(sc, "A");
    CELLSB_REQUIRE_ADMISSION_VARIANT(sc);
    std::this_thread::sleep_for(Ms(1500));
    const std::size_t l2Park1 = l2OnConn(sc, c1, f1->t - Ms(100), *r1 + Ms(300));
    const auto close1 = sc.events().closeOf(c1, f1->t);
    unsigned voidOnNewConn = 0;
    for (const auto& o: sc.events().opensOf(a.urlh, f1->t))
    {
        voidOnNewConn += static_cast<unsigned>(voidLinesOf(sc.echo(), o.conn, o.t, Clock::now()));
    }
    const bool sDoneInPark = sc.finished("S1") && sc.finished("S2");
    detail += "p1{L2inPark=" + std::to_string(l2Park1) +
              " close=" + (close1 ? close1->reason : std::string("none")) +
              " voidOnNewConn=" + std::to_string(voidOnNewConn) +
              " smallDone=" + (sDoneInPark ? "1" : "0") + "}";
    if (l2Park1 >= 2)
    {
        sc.heal("A");
        return sc.report(Outcome::Red, "signature=REFIRE " + detail);
    }
    const bool phase1 =
        l2Park1 == 1 && close1 && close1->reason == "ackstall" && voidOnNewConn == 0;
    // Phase 2: the worker held 1.5 s inside closeWS at the honour of the next fire.
    const auto closeHeld = std::make_shared<std::atomic<int>>(0);
    const auto closeConn = std::make_shared<std::atomic<const void*>>(nullptr);
    sc.setCloseHook(
        [closeHeld, closeConn, urlh = a.urlh](const ConnClose& c)
        {
            int expected = 1;
            if (c.urlh == urlh && c.reason == "ackstall" &&
                closeHeld->compare_exchange_strong(expected, 2))
            {
                closeConn->store(c.conn);
                std::this_thread::sleep_for(Ms(1500));
            }
        });
    const auto since2 = Clock::now();
    if (!rearmAfterCredit(sc, a, close1 ? close1->t : f1->t, HealAt::Close))
    {
        return invalid(InvalidCode::NotEngaged, "A never credited after phase 1: " + detail);
    }
    closeHeld->store(1);
    const auto f2 = nextFireOn(sc, "A", since2, 60000);
    (void)sc.waitFor(
        [&closeHeld]()
        {
            return closeHeld->load() == 2;
        },
        10000);
    std::this_thread::sleep_for(Ms(2500));
    sc.setCloseHook({});
    if (!f2 || closeHeld->load() != 2 || closeConn->load() != f2->conn)
    {
        return invalid(InvalidCode::NotEngaged,
                       "the close of A's second fire was not held: " + detail);
    }
    const auto close2 = sc.events().closeOf(f2->conn, f2->t);
    const std::size_t l2Park2 =
        l2OnConn(sc, f2->conn, f2->t - Ms(100), (close2 ? close2->t : f2->t) + Ms(1800));
    detail += " p2{L2inCloseHold=" + std::to_string(l2Park2) + "}";
    if (l2Park2 >= 2)
    {
        sc.heal("A");
        return sc.report(Outcome::Red, "signature=CLOSE_REFIRE " + detail);
    }
    const bool phase2 = l2Park2 == 1;
    const auto w1 = sc.file("W1");
    // Phase 2b: a fire inside a blocked send held G_rel + 3 s, then the honour read
    // held 3 s after the send returned.
    const auto since2b = Clock::now();
    const bool credited2b = sc.waitFor(
        [&sc, &a, since = close2 ? close2->t : f2->t]()
        {
            const auto lc = sc.events().lastCredit(a.fileno);
            return lc && *lc > since;
        },
        30000);
    if (!credited2b)
    {
        return invalid(InvalidCode::NotEngaged, "A never credited after phase 2: " + detail);
    }
    sc.arm(blockSilence("A", 0, ArmAt::Manual));
    const auto f2b = nextFireOn(sc, "A", since2b, 60000);
    if (!f2b)
    {
        sc.heal("A");
        return invalid(InvalidCode::NotEngaged, "no fire inside A's blocked send: " + detail);
    }
    const auto fc2b = checkFire(*f2b, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
    const auto g2b = graceBoundsMs(fc2b, 128.0 * 1024, 2.0 * kMiB);
    // G_rel + 3 s (the upper bound of the grace, at most 20 s: a 9.5 s+ block is past the floor).
    std::this_thread::sleep_until(f2b->t + Ms(std::min<long long>(g2b.second, 20000) + 3000));
    park.request(a.url, 3000);
    sc.heal("A");
    const auto p2b = park.waitParked(5000);
    const auto r2b = park.waitReleased(10000);
    std::this_thread::sleep_for(Ms(1500));
    const auto l7p2b = l7Lines(sc, a.urlh, f2b->t, Clock::now());
    const bool w1In2b = admitLineAt(sc.echo(), w1.urlh, f2b->t).has_value();
    const bool void2b = r2b && voidLinesOf(sc.echo(), f2b->conn, *r2b - Ms(100), Clock::now()) > 0;
    const auto l2f2b = findL2(sc.echo(), *f2b, sc.releasedAt());
    const bool blocked2b = l2f2b && lineFieldInt(l2f2b->text, "sendBlocked").value_or(0) == 1;
    detail += " p2b{sendBlocked=" + std::string(blocked2b ? "1" : "0") +
              " parked=" + (p2b && park.conn() == f2b->conn ? "1" : "0") +
              " L7=" + std::to_string(l7p2b.size()) + " w1Admitted=" + (w1In2b ? "1" : "0") +
              " void=" + (void2b ? "1" : "0") + "}";
    if (!p2b || park.conn() != f2b->conn || !blocked2b)
    {
        return invalid(InvalidCode::NotEngaged,
                       "phase 2b: the fire was not inside the blocked send or its honour read "
                       "was not held: " +
                           detail);
    }
    if (!l7p2b.empty())
    {
        (void)waitAllFinished(sc, 240000);
        return sc.report(Outcome::Red, "signature=L7_AFTER_PROGRESS " + detail);
    }
    const bool phase2b = !w1In2b && void2b;
    // Phase 3: the unhonoured-fire release's proof, the honour read held past the grace (worker
    // outside a send).
    const auto since3 = Clock::now();
    if (!rearmAfterCredit(sc, a, r2b ? *r2b : f2b->t, std::nullopt))
    {
        return invalid(InvalidCode::NotEngaged, "A never credited after phase 2b: " + detail);
    }
    park.request(a.url, 120000);
    const auto f3 = nextFireOn(sc, "A", since3, 60000);
    const auto p3 = park.waitParked(5000);
    if (!f3 || !p3 || park.conn() != f3->conn)
    {
        park.release();
        return invalid(InvalidCode::NotEngaged,
                       "the honour read of A's third fire was not held: " + detail);
    }
    std::this_thread::sleep_for(Ms(500));
    const auto fc3 = checkFire(*f3, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
    const auto g3 = graceBoundsMs(fc3, 128.0 * 1024, 2.0 * kMiB);
    const long long holdMs = std::max<long long>(13000, g3.second + 3000);
    std::this_thread::sleep_until(f3->t + Ms(holdMs));
    const auto l7 = l7Lines(sc, a.urlh, f3->t, Clock::now());
    // W1's admission and U_A's (none while parked): their L1 admit lines.
    const auto w1Admit =
        l7.empty() ? std::nullopt : admitLineAt(sc.echo(), w1.urlh, l7.front().when);
    const bool uaReadmitted =
        !l7.empty() && admitLineAt(sc.echo(), a.urlh, l7.front().when).has_value();
    park.release();
    const auto r3 = park.waitReleased(5000);
    sc.heal("A");
    std::this_thread::sleep_for(Ms(1500));
    const auto close3 = sc.events().closeOf(f3->conn, f3->t);
    // A server frame after the park voids the fire instead of the close (the product's rule, as
    // in phase 2b).
    const bool void3 = r3 && voidLinesOf(sc.echo(), f3->conn, *r3 - Ms(100), Clock::now()) > 0;
    // The unhonoured-fire release at the 10 s floor: the worker is outside a send (inSend=0) and
    // the fire's frame was not blocked (sendBlocked=0).
    const long long l7AfterFireMs = l7.empty() ? -1 : msBetween(f3->t, l7.front().when);
    const long long inSend = l7.empty() ? -1 : lineFieldInt(l7.front().text, "inSend").value_or(-1);
    const auto l2f3 = findL2(sc.echo(), *f3, sc.releasedAt());
    const long long blocked3 = l2f3 ? lineFieldInt(l2f3->text, "sendBlocked").value_or(-1) : -1;
    constexpr long long kRc6FloorMs = 10000;
    constexpr long long kPassMs = 1500;
    const std::string noClose3 = void3 ? "void" : "none";
    detail +=
        " p3{holdMs=" + std::to_string(holdMs) + " L7=" + std::to_string(l7.size()) +
        " L7AfterFireMs=" + std::to_string(l7AfterFireMs) + " inSend=" + std::to_string(inSend) +
        " sendBlocked=" + std::to_string(blocked3) + " w1Admitted=" + (w1Admit ? "1" : "0") +
        " uaReadmittedInPark=" + (uaReadmitted ? "1" : "0") +
        " close=" + (close3 && r3 && close3->t >= *r3 - Ms(100) ? close3->reason : noClose3) + "}";
    if (l7.empty())
    {
        sc.heal("A");
        (void)waitAllFinished(sc, 240000);
        return sc.report(Outcome::Red, "signature=NO_RC6_RELEASE " + detail);
    }
    const bool phase3 = l7.size() == 1 && l7AfterFireMs >= kRc6FloorMs - kPassMs &&
                        l7AfterFireMs <= kRc6FloorMs + kPassMs && inSend == 0 && blocked3 == 0 &&
                        w1Admit.has_value() && !uaReadmitted &&
                        ((close3 && close3->reason == "ackstall") || (!close3 && void3));
    // Everything completes.
    sc.heal("A");
    const bool allDone = waitAllFinished(sc, 240000);
    bool completed = allDone;
    for (const auto& f: sc.files())
    {
        completed = completed && sc.completed(f.role.id);
    }
    const auto mo = sc.verify({}, /*requireAll=*/completed);
    detail += std::string(" completed=") + (completed ? "1" : "0") + " MO=" + mo.str() +
              " wallMs=" + std::to_string(msSince(t0));
    const bool green = phase1 && phase2 && phase2b && phase3 && completed && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadPinnedStallTest, SPinFreeze_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinFreeze_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallSeconds w0(10);
    ScopedAckStallWindow ackWindow;
    auto spec = freezeSpec("SPinFreeze_Seam");
    spec.expect.a2noR65 = 'R'; // FREEZE_COUNTED
    StallScenario sc(*this, spec);
    ScopedManagerHold holds(ScopedManagerHold::Where::Poll, 15000);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runManagerFreezeCell(sc, holds, /*checkPoolsHolds=*/false));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinFreeze_ManagerHeld_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinFreeze_ManagerHeld_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallSeconds w0(10);
    ScopedAckStallWindow ackWindow;
    auto spec = freezeSpec("SPinFreeze_ManagerHeld_Seam");
    spec.roles = {restoredRole("A", SizeRole::Big, 64 * kMiB)};
    spec.expect.a2noR65 = 'G';
    StallScenario sc(*this, spec);
    ScopedManagerHold holds(ScopedManagerHold::Where::CheckPools, 15000);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runManagerFreezeCell(sc, holds, /*checkPoolsHolds=*/true));
#endif
}

// SPinFreeze_RealSigstop (local, Linux): the freeze detector against a real process stop. As
// SPinFreeze_Seam with the relay's HOLD_BOTH(absorb=all) and SIGSTOPs of the test process from a
// forked helper (15 s, 3 times, 4 s apart), then the relay heals. Per stop a freeze line (a stop
// outside the manager's poll is missed: recorded); gated: >= 2 of 3 detected (else NOT_ENGAGED);
// every L2 on A within W of a freeze line has afterFreeze=1 and episode=0; 0 L3; A completes; MO.
// RED (a2-R6-5): an L3 with all three stops detected (FREEZE_COUNTED); with fewer detected the
// a2-R6-5 run is recorded only.
TEST_F(SdkWsUploadPinnedStallTest, SPinFreeze_RealSigstop)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinFreeze_RealSigstop___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef __linux__
    GTEST_SKIP() << "Linux only (SIGSTOP from a forked helper)";
#elif !defined(NDEBUG)
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallSeconds w0(10);
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "SPinFreeze_RealSigstop";
    spec.conns = 3;
    spec.roles = {restoredRole("A", SizeRole::Big, 256 * kMiB)};
    spec.silences = {poolRateGated(
        relaySilence("A",
                     relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll),
                     /*healOnFire=*/false))};
    spec.useRelay = true;
    spec.expect = {'-', '-', '-', 'G'};
    spec.expect.a2noR65 = 'R'; // FREEZE_COUNTED (all three stops detected)
    StallScenario sc(*this, spec, relay());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&sc]()
        {
            return sc.armedAt("A").has_value() || sc.gateFailed("A");
        },
        kPoolRateGateTimeoutMs + 15000);
    if (!sc.armedAt("A"))
    {
        if (const auto inv = sc.validity("A"))
        {
            sc.cleanup();
            FAIL() << invalidMessage(inv->first, inv->second);
        }
        sc.cleanup();
        FAIL() << invalidMessage(InvalidCode::NotEngaged, "A was never armed");
    }
    const auto armAt = *sc.armedAt("A");
    SigstopHelper stops(1000, 15000, 4000, 3);
    ASSERT_TRUE(stops.start()) << "fork failed";
    stops.join();
    std::this_thread::sleep_for(Ms(4000));
    if (auto* t = sc.targeting())
    {
        t->deactivate(a.url);
    }
    relay()->resume();
    if (const auto inv = sc.validity("A"))
    {
        sc.cleanup();
        FAIL() << invalidMessage(inv->first, inv->second);
    }
    const auto freezes = sc.echo().lines(kFreezeMarker, armAt);
    unsigned detected = 0;
    for (const auto& [s, e]: stops.windows())
    {
        bool hit = false;
        for (const auto& l: freezes)
        {
            hit = hit || (l.when >= s && l.when <= e + Ms(3000));
        }
        detected += hit ? 1u : 0u;
    }
    unsigned nearFreeze = 0;
    unsigned nearFreezeNeutral = 0;
    for (const auto& l: l2LinesOf(sc, a.urlh, armAt))
    {
        bool inFreezeWindow = false;
        for (const auto& fl: freezes)
        {
            inFreezeWindow =
                inFreezeWindow || (l.when >= fl.when && l.when <= fl.when + Ms(ackStallW0Ms()));
        }
        if (inFreezeWindow)
        {
            ++nearFreeze;
            nearFreezeNeutral += lineFieldInt(l.text, "afterFreeze").value_or(0) == 1 &&
                                         lineFieldInt(l.text, "episode").value_or(-1) == 0 ?
                                     1u :
                                     0u;
        }
    }
    const std::size_t l3 = urlhLines(sc, kL3Marker, a.urlh, sc.releasedAt());
    std::string detail = "stopsDetected=" + std::to_string(detected) +
                         "/3 freezeLines=" + std::to_string(freezes.size()) +
                         " L2nearFreeze=" + std::to_string(nearFreeze) +
                         " neutral=" + std::to_string(nearFreezeNeutral) +
                         " L3=" + std::to_string(l3);
    if (detected < 2)
    {
        sc.cleanup();
        FAIL() << invalidMessage(InvalidCode::NotEngaged,
                                 "fewer than 2 of 3 stops detected: " + detail);
    }
    if (l3 > 0)
    {
        Expect e = spec.expect;
        if (detected < 3)
        {
            e.a2noR65 = '-'; // recorded only: a missed stop leaves the arm's count open
        }
        EXPECT_TRUE(
            reportVerdict(spec.cell, e, Outcome::Red, "signature=FREEZE_COUNTED " + detail));
        return;
    }
    const bool done = sc.waitFor(
                          [&sc]()
                          {
                              return sc.finished("A");
                          },
                          300000) &&
                      sc.completed("A");
    const auto mo = sc.verify({}, /*requireAll=*/done);
    detail += std::string(" completed=") + (done ? "1" : "0") + " MO=" + mo.str() +
              " wallMs=" + std::to_string(msSince(t0));
    const bool green = nearFreeze == nearFreezeNeutral && done && mo.ok;
    EXPECT_TRUE(sc.report(green ? Outcome::Green : Outcome::RedOther, detail));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinStuckReader_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinStuckReader_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    // R6775_TURN_MAX_DS: the turn limit (600 ds; the a2-turn0 runner sets 0: the limit off).
    ScopedTurnLimit turn(static_cast<::mega::dstime>(envInt("R6775_TURN_MAX_DS", 600)));
    ScopedStuckReader reader(300000);
    ScenarioSpec spec;
    spec.cell = "SPinStuckReader_Seam";
    spec.roles = {restoredRole("A", SizeRole::Big, 32 * kMiB),
                  restoredRole("B", SizeRole::Big, 24 * kMiB)};
    spec.beforeRelease = [&reader]()
    {
        reader.arm();
    };
    spec.expect = {'-', '-', '-', 'G'};
    spec.expect.a2turn0 = 'R'; // SLOT_HELD
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runStuckReaderCell(sc, reader));
#endif
}

TEST_F(SdkWsUploadPinnedStallTest, SPinHonourRace_Seam)
{
    LOG_info << "___TEST SdkWsUploadPinnedStallTest.SPinHonourRace_Seam___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScopedHonourReadPark park;
    ScenarioSpec spec;
    spec.cell = "SPinHonourRace_Seam";
    spec.conns = 1;
    Role s1 = restoredRole("S1", SizeRole::Small, 512 * kKiB, /*group=*/1);
    s1.pauseBeforeQuit = true;
    Role s2 = restoredRole("S2", SizeRole::Small, 512 * kKiB, /*group=*/1);
    s2.pauseBeforeQuit = true;
    spec.roles = {restoredRole("A", SizeRole::Big, 64 * kMiB),
                  restoredRole("W1", SizeRole::Big, 24 * kMiB),
                  s1,
                  s2};
    // Healed at the ack-stall close of its first fire (HealAt::Close), not at the fire: the parked
    // connection stays silent through the honour read whatever the worker's position.
    SilenceSpec silenceA = poolRateGated(capSilence("A", kCap4M, /*healOnFire=*/true));
    silenceA.healAt = HealAt::Close;
    spec.silences = {silenceA};
    spec.gateCapBps = kGateCapBps;
    // The cap stays after the gate, so A cannot finish between the phases whatever the link (the
    // cell was INVALID_NOT_ENGAGED on a fast link with the cap lifted).
    spec.capBps = kGateCapBps;
    spec.expect = {'-', '-', '-', 'G'};
    spec.expect.a2noR64 = 'R'; // REFIRE (phase 1)
    spec.expect.a2noFB05 = 'R'; // CLOSE_REFIRE (phase 2)
    spec.expect.a2noRev64 = 'R'; // L7_AFTER_PROGRESS (phase 2b)
    spec.expect.a2noRC6 = 'R'; // NO_RC6_RELEASE (phase 3)
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runHonourRaceCell(sc, park));
#endif
}
