/**
 * @file SdkWsUploadPinnedFalseFire_test.cpp
 * @brief SDK-6775 false-fire and detection cells of restored (pinned) WS uploads on slow and
 *        lossy links (SdkWsUploadPinnedFalseFireTest).
 *
 * The per-pool watchdog of an admitted pinned pool must not fire on a healthy slow link (FP-*)
 * and must still detect a silent server in time on one (DET-*). These cells are local-only
 * (R6775_LOCAL=1): the runner shapes the client's network namespace (netem) and starts the
 * standalone silent_relay process outside it, so the shaped link lies between the client and the
 * relay. Environment set by the runner:
 *  - R6775_SHAPING: the profile the runner applied (10kbit, 128kbit, 1mbit, loss5, poorRTT,
 *    ge-capped, none); a cell whose registered profile differs is INVALID_SHAPING.
 *  - R6775_RELAY_CTL: the relay's AF_UNIX control socket (DET cells; POSIX only).
 *  - R6775_FP_OBSERVE_S: overrides the observation window (smoke runs; FP-cap10K keeps >= 120 s).
 *  - R6775_CAP_DIV: FP-cap10K divides its app cap by this once the pools' rates are known (the
 *    "cap / 4 mid-run" variant).
 * A false fire is never waived: it is a finding against the window constants, recorded with the
 * L2 fields.
 */

#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/SdkWsUploadTest.h"
#include "wsupload/headers/SilentRelay.h"
#include "wsupload/headers/SilentRelayControl.h"
#include "wsupload/headers/WsRestoreCellsB.h"
#include "wsupload/headers/WsRestoreHarness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

class SdkWsUploadPinnedFalseFireTest: public SdkWsUploadTest
{
protected:
    void TearDown() override
    {
#ifndef NDEBUG
        ::mega::globalMegaTestHooks.wsUrlSeamHook.reset();
        ::mega::test::wsupload::restore::clearRestoreHooks();
        if (mRemote)
        {
            mRemote->resume();
            if (!megaApi.empty() && megaApi[0])
            {
                ::mega::test::wsupload::restore::cellsb::routeDirect(*megaApi[0]);
            }
        }
#endif
        SdkWsUploadTest::TearDown();
        mRemote.reset();
    }

    std::unique_ptr<::sdk_test::ISilentRelay> mRemote;
};

#ifndef NDEBUG

namespace
{

using namespace ::mega::test::wsupload::restore;
using namespace ::mega::test::wsupload::restore::cellsb;

// INVALID_SHAPING unless the runner applied the cell's registered profile.
std::optional<std::string> shapingMismatch(const std::string& registered)
{
    const std::string applied = envStr("R6775_SHAPING");
    if (applied != registered)
    {
        return "registered shaping " + registered + ", runner applied '" + applied + "'";
    }
    return std::nullopt;
}

long long observeMs(const long long registeredMs)
{
    const long long s = envInt("R6775_FP_OBSERVE_S", 0);
    return s > 0 ? s * 1000 : registeredMs;
}

Role restored(const std::string& id,
              const SizeRole r,
              const std::size_t want,
              const std::size_t pre = 0)
{
    Role x;
    x.id = id;
    x.sizeRole = r;
    x.want = want;
    x.restored = true;
    x.pre = pre;
    return x;
}

Role fresh(const std::string& id, const SizeRole r, const std::size_t want)
{
    Role x;
    x.id = id;
    x.sizeRole = r;
    x.want = want;
    x.restored = false;
    return x;
}

struct FalseFireLimits
{
    unsigned pinnedFiresMax = 0; // pinned fires in the window
    double pinnedFiresPerConnHourMax = -1; // < 0: not used
    bool l7Allowed = false;
    bool invalidationsAllowed = false;
    // Validity (else NOT_ENGAGED), where the build publishes a pinned window: E1 shows every
    // restored file's pool at rateSrc=pool with bytes in flight at least once in the window.
    bool requirePoolWindow = false;
    // After the window: lift the app cap, wait for every file and verify all of them (MO with a
    // download; RO for a file restarted after an invalidation).
    bool completeAfterWindow = false;
    // Validity (else NOT_ENGAGED), where the build publishes a pinned window: some connection of a
    // restored file's pool was idle (nothing in flight) for longer than the window published at
    // the staging that ended the idle period (idleOverWindow).
    bool requireIdleOverWindow = false;
    // > 1: once every restored pool shows its own rate (or 60 s passed where the build publishes
    // none), the app cap is divided by this, so the grant period outgrows the window.
    long long capDivisor = 1;
};

// A connection idle (nothing in flight) for longer than its window, then a staging: the pinned
// stall clock must run from the staging there (a clock on the stale stamps would fire).
struct IdleOverWindow
{
    bool published = false; // the build publishes a pinned window for the pool
    unsigned stagings = 0; // idle periods ended by a staging
    unsigned over = 0; // ... of which longer than the window at that staging
    long long maxIdleMs = -1;
    long long wAtMaxIdleMs = -1;
};

// Idle periods of the OPEN connections of the pinned pool of `urlh` in [from, to], from E1: the
// idle time is the age of the connection's newest stamp (min of the inbound and send ages) at its
// last sample with nothing in flight, plus the time to the sample that shows a chunk in flight.
IdleOverWindow idleOverWindow(const E1History& e1,
                              const std::string& urlh,
                              const Clock::time_point from,
                              const Clock::time_point to)
{
    IdleOverWindow r;
    std::map<std::uint16_t, std::pair<Clock::time_point, long long>> lastIdle;
    for (const auto& smp: e1.samples())
    {
        if (smp.t < from || smp.t > to)
        {
            continue;
        }
        const auto* p = poolOfUrlh(smp.s, urlh, true);
        if (!p)
        {
            continue;
        }
        const auto w = pinnedWindowMs(smp.s, urlh);
        r.published = r.published || w.has_value();
        for (const auto& c: p->conns)
        {
            if (c.readyState != 1 || !c.localPort)
            {
                continue;
            }
            if (c.inFlightChunks == 0)
            {
                if (c.lastInboundAgeDs >= 0 && c.lastSendAgeDs >= 0)
                {
                    lastIdle[c.localPort] = {
                        smp.t,
                        static_cast<long long>(std::min(c.lastInboundAgeDs, c.lastSendAgeDs)) *
                            100};
                }
                continue;
            }
            const auto it = lastIdle.find(c.localPort);
            if (it == lastIdle.end())
            {
                continue;
            }
            const long long idleMs = it->second.second + msBetween(it->second.first, smp.t);
            lastIdle.erase(it);
            ++r.stagings;
            if (w && idleMs > *w)
            {
                ++r.over;
            }
            if (idleMs > r.maxIdleMs)
            {
                r.maxIdleMs = idleMs;
                r.wAtMaxIdleMs = w ? *w : -1;
            }
        }
    }
    return r;
}

// Divides the app cap by `divisor` once every restored pool of the scenario shows its own rate in
// E1 (at most 300 s), or after 60 s where the build publishes no pinned window. Returns the time.
Clock::time_point divideCapOncePoolRatesKnown(StallScenario& sc, const long long divisor)
{
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&sc, t0]()
        {
            const auto last = sc.e1().last();
            if (!last)
            {
                return false;
            }
            bool published = armHasPinnedWatchdog(declaredArm());
            bool all = true;
            for (const auto& f: sc.files())
            {
                if (!f.role.restored)
                {
                    continue;
                }
                const auto* p = poolOfUrlh(last->s, f.urlh, true);
                published = published || (p && !p->rateSrc.empty());
                all = all && p && p->rateSrc == "pool";
            }
            return published ? all : msSince(t0) > 60000;
        },
        300000);
    sc.api().setMaxUploadSpeed(sc.spec().capBps / divisor);
    printLine("[R6775_CAPDIV] cell=" + sc.spec().cell +
              " capBps=" + std::to_string(sc.spec().capBps / divisor) +
              " afterMs=" + std::to_string(msSince(t0)));
    return Clock::now();
}

// Observes the restored scenario for `windowMs`: counts pinned fires (the L2 fields of each are
// logged), L7 lines and invalidations, records the progress and E1 rateSrc and w of every restored
// file's pool at every sample, then MO on the files that completed (or on all of them,
// completeAfterWindow).
bool runFalseFireCell(StallScenario& sc, const long long windowMs, const FalseFireLimits& lim)
{
    const auto t0 = Clock::now();
    if (lim.capDivisor > 1 && sc.spec().capBps > 0)
    {
        (void)divideCapOncePoolRatesKnown(sc, lim.capDivisor);
    }
    (void)sc.waitFor(
        [&sc]()
        {
            for (const auto& f: sc.files())
            {
                if (!sc.finished(f.role.id))
                {
                    return false;
                }
            }
            return true;
        },
        windowMs);
    const long long elapsedMs = msSince(t0);
    if (const auto last = sc.e1().last())
    {
        if (const auto why = noAdmissionReason(last->s))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::NoAdmission, *why);
            return false;
        }
    }
    std::set<std::string> pinnedUrlh;
    for (const auto& f: sc.files())
    {
        if (f.role.restored)
        {
            pinnedUrlh.insert(f.urlh);
        }
    }
    unsigned pinnedFires = 0;
    unsigned classFires = 0;
    for (const auto& f: sc.events().fires())
    {
        if (pinnedUrlh.count(f.urlh))
        {
            ++pinnedFires;
            const auto fc =
                checkFire(f, sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), /*pinnedGate=*/true);
            printLine("[R6775_FALSE_FIRE] cell=" + sc.spec().cell + " urlh=" + f.urlh + " " +
                      fireCheckText(fc) + " l2=" + fc.l2);
        }
        else
        {
            ++classFires;
        }
    }
    // Pinned connection-hours from the E1 history (OPEN connections of pinned pools).
    double pinnedConnMs = 0;
    std::optional<Clock::time_point> prevT;
    for (const auto& smp: sc.e1().samples())
    {
        unsigned open = 0;
        for (const auto& p: smp.s.pools)
        {
            open += p.pinned ? p.openConns : 0u;
        }
        if (prevT)
        {
            pinnedConnMs +=
                static_cast<double>(open) * static_cast<double>(msBetween(*prevT, smp.t));
        }
        prevT = smp.t;
    }
    const double connHours = pinnedConnMs / 3600000.0;
    const std::size_t l7 = sc.lines(kL7Marker);
    const std::size_t invalidations = sc.events().invalidations().size();
    m_off_t confirmed = 0;
    if (const auto last = sc.e1().last())
    {
        for (const auto& f: last->s.files)
        {
            confirmed += f.confirmed;
        }
    }
    bool green = pinnedFires <= lim.pinnedFiresMax || lim.pinnedFiresPerConnHourMax >= 0;
    if (lim.pinnedFiresPerConnHourMax >= 0)
    {
        green = connHours <= 0 ||
                static_cast<double>(pinnedFires) / connHours <= lim.pinnedFiresPerConnHourMax;
    }
    green = green && (lim.l7Allowed || l7 == 0) && (lim.invalidationsAllowed || invalidations == 0);
    std::string detail =
        "windowMs=" + std::to_string(elapsedMs) + " pinnedFires=" + std::to_string(pinnedFires) +
        " classFires=" + std::to_string(classFires) +
        " pinnedConnHours=" + std::to_string(connHours) + " L7=" + std::to_string(l7) +
        " invalidations=" + std::to_string(invalidations) +
        " confirmedInFlightFiles=" + std::to_string(confirmed);
    const auto windowEnd = t0 + Ms(elapsedMs);
    std::string coldPools;
    bool idleEngaged = false;
    for (const auto& f: sc.files())
    {
        if (!f.role.restored)
        {
            continue;
        }
        const auto engaged = poolWindowEngaged(sc.e1(), f.urlh, t0, windowEnd);
        detail += " " + f.role.id +
                  "{poolWindow=" + (engaged ? (*engaged ? "engaged" : "cold") : "unpublished") +
                  " e1w=" + pinnedWindowTimeline(sc.e1(), f.urlh, t0, windowEnd) + "}";
        if (lim.requirePoolWindow && engaged && !*engaged)
        {
            coldPools += (coldPools.empty() ? "" : ",") + f.role.id;
        }
        if (lim.requireIdleOverWindow)
        {
            const auto idle = idleOverWindow(sc.e1(), f.urlh, t0, windowEnd);
            detail += " " + f.role.id + "{idleOverWindow=" + std::to_string(idle.over) + "/" +
                      std::to_string(idle.stagings) +
                      " maxIdleMs=" + std::to_string(idle.maxIdleMs) +
                      " wAtMaxIdleMs=" + std::to_string(idle.wAtMaxIdleMs) +
                      (idle.published ? "" : " unpublished") + "}";
            idleEngaged = idleEngaged || !idle.published || idle.over > 0;
        }
    }
    if (lim.requireIdleOverWindow && !idleEngaged)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "no connection idle longer than its window before a "
                                        "staging: " +
                                            detail);
        return false;
    }
    if (!coldPools.empty())
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "no E1 sample at rateSrc=pool with bytes in flight for " +
                                            coldPools + ": " + detail);
        return false;
    }
    if (!lim.completeAfterWindow)
    {
        // The files that completed are verified (no MAC gaps in the run).
        const auto mo = sc.verify({}, /*requireAll=*/false, {}, /*requireDownload=*/false);
        detail += " MO(completed)=" + mo.str();
        return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
    }
    sc.api().setMaxUploadSpeed(-1);
    const bool done = sc.waitFor(
        [&sc]()
        {
            for (const auto& f: sc.files())
            {
                if (!sc.finished(f.role.id))
                {
                    return false;
                }
            }
            return true;
        },
        180000);
    std::set<std::string> restarted;
    std::map<std::string, Clock::time_point> restartAt;
    for (const auto& f: sc.files())
    {
        const auto inv =
            f.role.restored ? sc.events().invalidationsOf(f.urlh) : std::vector<KeyedEvent>{};
        if (!inv.empty())
        {
            (void)sc.recordRestart(f.role.id);
            restarted.insert(f.role.id);
            restartAt[f.role.id] = inv.front().t;
        }
    }
    const auto mo = sc.verify(restarted, /*requireAll=*/true, restartAt);
    detail += std::string(" completedAfterWindow=") + (done ? "1" : "0") + " MO+RO=" + mo.str();
    return sc.report(green && done && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

// The cold phase of a restored pinned pool, from E1 (FP_128k_coldtail_*, FP_10k_cold): per
// connection the largest silence min(lastInboundAgeDs, lastSendAgeDs) with E1 rateSrc and w at
// that sample, and the largest send-accept gap (lastSendAgeDs).
struct ColdPhase
{
    bool published = false; // E1 showed a pinned window for the pool
    long long maxSilenceMs = -1;
    std::string srcAtMax = "-";
    long long wAtMaxMs = -1;
    bool floorSilence = false; // a silence above the threshold at rateSrc=floor
    long long maxAcceptGapMs = -1;
    std::string perConn; // port:silence/rateSrc/w
};

ColdPhase coldPhaseOf(const E1History& e1,
                      const std::string& urlh,
                      const Clock::time_point from,
                      const Clock::time_point to,
                      const long long thresholdMs)
{
    ColdPhase r;
    std::map<std::uint16_t, std::pair<long long, std::string>> perPort;
    for (const auto& smp: e1.samples())
    {
        if (smp.t < from || smp.t > to)
        {
            continue;
        }
        const auto* p = poolOfUrlh(smp.s, urlh, true);
        if (!p)
        {
            continue;
        }
        const auto w = pinnedWindowMs(smp.s, urlh);
        const std::string src = p->rateSrc.empty() ? std::string("-") : p->rateSrc;
        r.published = r.published || !p->rateSrc.empty();
        for (const auto& c: p->conns)
        {
            if (c.readyState != 1 || !c.localPort || c.lastInboundAgeDs < 0 || c.lastSendAgeDs < 0)
            {
                continue;
            }
            const long long silenceMs =
                static_cast<long long>(std::min(c.lastInboundAgeDs, c.lastSendAgeDs)) * 100;
            r.maxAcceptGapMs =
                std::max(r.maxAcceptGapMs, static_cast<long long>(c.lastSendAgeDs) * 100);
            const std::string at =
                std::to_string(silenceMs) + "ms/" + src + "/w=" + (w ? std::to_string(*w) : "-");
            auto& pp = perPort[c.localPort];
            if (silenceMs >= pp.first)
            {
                pp = {silenceMs, at};
            }
            if (silenceMs > r.maxSilenceMs)
            {
                r.maxSilenceMs = silenceMs;
                r.srcAtMax = src;
                r.wAtMaxMs = w ? *w : -1;
            }
            r.floorSilence = r.floorSilence || (silenceMs > thresholdMs && src == "floor");
        }
    }
    for (const auto& [port, v]: perPort)
    {
        r.perConn += (r.perConn.empty() ? "" : ",") + std::to_string(port) + ":" + v.second;
    }
    return r;
}

// FP-128k-coldtail: A restores with exactly C chunks of 1 MiB left, all staged at once on
// its C connections and nothing follows, on a 128 kbit/s link: no credit for minutes, no rate of
// any kind, the floor window. Gated: 0 fires on A, 0 L7, 0 invalidations, A completes, MO.
// Validity: exactly C MiB left at the restore (else INVALID_STAGING); some connection silent
// (min of its inbound and send ages) > 45 s, at E1 rateSrc=floor where the build publishes a
// pinned window (else NOT_ENGAGED). Recorded per connection: the largest silence, rateSrc, w.
bool runColdTailCell(StallScenario& sc, const int conns, const long long limitMs)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    std::optional<m_off_t> left;
    (void)sc.waitFor(
        [&sc, &a, &left]()
        {
            const auto last = sc.e1().last();
            const auto* e = last ? findFileByTag(last->s, a.tag) : nullptr;
            if (e)
            {
                left = e->size - e->confirmed;
            }
            return left.has_value();
        },
        30000);
    const auto want = static_cast<m_off_t>(conns) * static_cast<m_off_t>(kMiB);
    if (!left || *left != want)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(
            InvalidCode::Staging,
            "A must restore with exactly " + std::to_string(want) +
                " bytes left, left=" + (left ? std::to_string(*left) : std::string("?")));
        return false;
    }
    const bool done = sc.waitFor(
        [&sc]()
        {
            return sc.finished("A");
        },
        limitMs);
    const auto cold = coldPhaseOf(sc.e1(), a.urlh, t0, Clock::now(), 45000);
    const auto fires = sc.firesOn("A");
    const std::size_t l7 = sc.lines(kL7Marker);
    const auto inv = sc.events().invalidationsOf(a.urlh);
    std::string detail =
        "C=" + std::to_string(conns) + " fires=" + std::to_string(fires.size()) +
        " L7=" + std::to_string(l7) + " invalidations=" + std::to_string(inv.size()) +
        " maxSilenceMs=" + std::to_string(cold.maxSilenceMs) + " rateSrcAtMax=" + cold.srcAtMax +
        " wAtMaxMs=" + std::to_string(cold.wAtMaxMs) + " perConn=[" + cold.perConn +
        "] completed=" + (done ? "1" : "0") + " wallMs=" + std::to_string(msSince(t0));
    const bool published = cold.published || armHasPinnedWatchdog(declaredArm());
    if (cold.maxSilenceMs <= 45000 || (published && !cold.floorSilence))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "no connection silent > 45 s at the floor window: " +
                                            detail);
        return false;
    }
    if (const auto last = sc.e1().last())
    {
        if (const auto why = noAdmissionReason(last->s))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::NoAdmission, *why);
            return false;
        }
    }
    const auto mo = sc.verify({}, /*requireAll=*/true);
    detail += " MO=" + mo.str();
    const bool green =
        done && sc.completed("A") && fires.empty() && l7 == 0 && inv.empty() && mo.ok;
    return sc.report(green ? Outcome::Green : Outcome::RedOther, detail);
}

// FP-10k-cold: the FP_128k shape at 10 kbit/s, observed from A's first open after the
// release to its first credit. Gated: 0 fires on A in that span. Recorded: the largest
// send-accept gap of A's connections (model: 52 s at C = 1, 419 s at C = 8), the largest silence
// with rateSrc and w. Validity (else NOT_ENGAGED): A credited within limitMs.
bool runColdFirstCreditCell(StallScenario& sc, const long long limitMs)
{
    const RoleFile a = sc.file("A");
    const auto t0 = Clock::now();
    (void)sc.waitFor(
        [&sc, &a]()
        {
            return sc.events().creditSpan(a.fileno, sc.releasedAt()).has_value() ||
                   sc.finished("A");
        },
        limitMs);
    const auto credit = sc.events().creditSpan(a.fileno, sc.releasedAt());
    const auto opens = sc.events().opensOf(a.urlh, sc.releasedAt());
    const auto from = opens.empty() ? sc.releasedAt() : opens.front().t;
    const auto to = credit ? credit->first : Clock::now();
    const auto cold = coldPhaseOf(sc.e1(), a.urlh, from, to, 45000);
    unsigned firesBefore = 0;
    for (const auto& f: sc.firesOn("A"))
    {
        firesBefore += f.t >= from && f.t <= to ? 1u : 0u;
    }
    std::string detail =
        "fires=" + std::to_string(firesBefore) + " openToFirstCreditMs=" +
        (credit ? std::to_string(msBetween(from, to)) : std::string("none")) +
        " maxAcceptGapMs=" + std::to_string(cold.maxAcceptGapMs) +
        " maxSilenceMs=" + std::to_string(cold.maxSilenceMs) + " rateSrcAtMax=" + cold.srcAtMax +
        " wAtMaxMs=" + std::to_string(cold.wAtMaxMs) + " perConn=[" + cold.perConn +
        "] L7=" + std::to_string(sc.lines(kL7Marker)) + " wallMs=" + std::to_string(msSince(t0));
    if (!credit)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(InvalidCode::NotEngaged,
                                        "A never credited within the limit: " + detail);
        return false;
    }
    if (const auto last = sc.e1().last())
    {
        if (const auto why = noAdmissionReason(last->s))
        {
            sc.cleanup();
            ADD_FAILURE() << invalidMessage(InvalidCode::NoAdmission, *why);
            return false;
        }
    }
    return sc.report(firesBefore == 0 ? Outcome::Green : Outcome::RedOther, detail);
}

// MP grace of a DET cell: the product's stall window for the bytes in flight on A's pool at the
// mpFrom fire (its L2 Bout), at the runner's line rate (R6775_SHAPING "<n>kbit" or "<n>mbit")
// instead of the pool's estimate: clamp(2 x Bout / line rate, 15 s, W_MAX). The pool re-sends
// that set on parallel connections that share the link, so the first ack is not one chunk's
// time. 15 s without a rate or a Bout.
long long detectionGraceMs(const long long boutBytes)
{
    constexpr long long kGraceMs = 15000;
    const std::string p = envStr("R6775_SHAPING");
    const std::string suffix = p.size() > 4 ? p.substr(p.size() - 4) : std::string();
    const long long unit = suffix == "kbit" ? 1000 : (suffix == "mbit" ? 1000000 : 0);
    long long n = 0;
    const char* end = p.data() + (unit ? p.size() - 4 : 0);
    const auto parsed = std::from_chars(p.data(), end, n);
    if (!unit || parsed.ec != std::errc() || parsed.ptr != end || n <= 0 || boutBytes <= 0)
    {
        return kGraceMs;
    }
    return std::clamp<long long>(2 * boutBytes * 1000 / (n * unit / 8), kGraceMs, kWMaxMs);
}

// DET: silence A mid-file (or from its first byte) on a shaped link: MD against both bounds,
// rate source as registered, MP after the recovery, MO once no upload of the cell is left.
bool runDetectionCell(StallScenario& sc,
                      const std::set<std::string>& rateSrc,
                      const long long capMs)
{
    const auto t0 = Clock::now();
    // The cap grows by as much as a frame or a write on A moved its stall clock before the fire.
    const AnchorFn fromArm = [&sc](const std::string& id)
    {
        return sc.armedAt(id).value_or(sc.releasedAt());
    };
    (void)waitQuietShifted(
        sc,
        {"A"},
        fromArm,
        [&sc]()
        {
            return !sc.firesOn("A").empty();
        },
        capMs);
    const std::string frames = serverFramesText(sc, "A", fromArm("A"));
    if (const auto inv = sc.validity("A"))
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(inv->first, inv->second);
        return false;
    }
    const auto fires = sc.firesOn("A");
    if (fires.empty())
    {
        return sc.report(Outcome::RedOther,
                         "nofire elapsedMs=" + std::to_string(msSince(t0)) + " " + frames);
    }
    const auto armed = sc.armedAt("A").value_or(sc.releasedAt());
    const auto fc =
        checkFire(fires.front(), sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
    const auto md = checkDetection(fc, armed, rateSrc);
    // A's finish budget is capMs from its last fire, for at most one fire per held connection:
    // requeued chunks restaged on a connection still held come back only at that connection's
    // own fire, a window after the pool's last inbound frame.
    const auto maxFires = static_cast<std::size_t>(sc.spec().conns);
    auto finishBy = Clock::now() + Ms(capMs);
    bool finished = false;
    for (;;)
    {
        finished = sc.waitFor(
            [&sc]()
            {
                return sc.finished("A");
            },
            std::max(0LL, msBetween(Clock::now(), finishBy)));
        const auto aFires = sc.firesOn("A");
        const auto next = aFires.back().t + Ms(capMs);
        if (finished || aFires.size() > maxFires || next <= finishBy)
        {
            break;
        }
        finishBy = next;
    }
    const auto finishedAt = Clock::now();
    // MP once A finished (progress after the fire exists only then), from the last fire of the
    // first fire's stall as evalTarget does (rule D): the first fire, then every consecutive later
    // fire logging sameStall=1.
    const auto allFires = sc.firesOn("A");
    const Fire* mpFrom = &allFires.front();
    long long mpBout = lineFieldInt(fc.l2, "Bout").value_or(0);
    for (std::size_t i = 1; i < allFires.size(); ++i)
    {
        const auto later =
            checkFire(allFires[i], sc.e1(), sc.events(), sc.echo(), sc.releasedAt(), true);
        if (lineFieldInt(later.l2, "sameStall").value_or(0) != 1)
        {
            break;
        }
        mpFrom = &allFires[i];
        mpBout = lineFieldInt(later.l2, "Bout").value_or(mpBout);
    }
    const RoleFile a = sc.file("A");
    const auto mp = checkProgress(allFires.front(),
                                  *mpFrom,
                                  a.tag,
                                  a.name,
                                  a.url,
                                  sc.e1(),
                                  sc.events(),
                                  sc.recorder(),
                                  a.urlh,
                                  a.fileno,
                                  detectionGraceMs(mpBout));
    const bool green = finished && sc.completed("A") && md.ok && fc.honoured && mp.ok;
    std::string detail =
        "MD=" + md.detail + " " + fireCheckText(fc) + " MP=" + mp.detail + " " + frames;
    // Fire waves on A (fires more than 1 s apart): one wave is the value without restaged chunks.
    std::size_t waves = 0;
    for (std::size_t i = 0; i < allFires.size(); ++i)
    {
        waves += i == 0 || msBetween(allFires[i - 1].t, allFires[i].t) > 1000 ? 1u : 0u;
    }
    detail += " fires=" + std::to_string(allFires.size()) + " waves=" + std::to_string(waves) +
              " finishMs=" +
              (finished ? std::to_string(msBetween(allFires.front().t, finishedAt)) :
                          std::string("never")) +
              (allFires.size() > maxFires ? " fires>conns" : "");
    // MO downloads only once no upload of the cell is left on the shaped link (DET_128k: behind
    // the siblings' upload queue no download connected within curl's 12 s). The others get what
    // is left of A's budget; then whatever still runs is cancelled and its end awaited.
    std::vector<std::string> ids;
    for (const auto& f: sc.files())
    {
        ids.push_back(f.role.id);
    }
    const auto allEnded = [&sc, &ids]()
    {
        return std::all_of(ids.begin(),
                           ids.end(),
                           [&sc](const std::string& id)
                           {
                               return sc.finished(id);
                           });
    };
    (void)sc.waitFor(allEnded, std::max(0LL, msBetween(Clock::now(), finishBy)));
    std::string cancelled;
    for (const auto& id: sc.cancelUnfinished(ids))
    {
        cancelled += (cancelled.empty() ? "" : ",") + id;
    }
    detail += cancelled.empty() ? "" : " cancelledBeforeMO=" + cancelled;
    if (!sc.waitFor(allEnded, 60000))
    {
        detail += " MO=FAILED | an upload still live 60 s after its cancel: no download";
        return sc.report(Outcome::RedOther, detail);
    }
    const auto mo = sc.verify({}, /*requireAll=*/false);
    detail += " MO=" + mo.str();
    return sc.report(green && mo.ok ? Outcome::Green : Outcome::RedOther, detail);
}

} // namespace

#define CELLSB_REQUIRE_SHAPING(PROFILE) \
    do \
    { \
        if (const auto why = shapingMismatch(PROFILE)) \
        { \
            WS_RESTORE_FAIL_INVALID(InvalidCode::Shaping, *why); \
        } \
    } \
    while (0)

#endif // NDEBUG

// ---------------------------------------------------------------------------------------------
// FP-cap10K: in-app 10 KB/s cap (no shaping), N = 2, C = 1 and 8. Valid only once both pools
// showed their own rate with bytes in flight; after the window the cap is lifted and both
// restored files are verified (MO, RO on a restart).
// ---------------------------------------------------------------------------------------------

#ifndef NDEBUG
namespace
{
void fpCap10K(SdkWsUploadPinnedFalseFireTest& t, ::SdkTest& base, const int conns, const char* cell)
{
    (void)t;
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    spec.roles = {restored("A", SizeRole::Big, 8 * kMiB), restored("B", SizeRole::Small, 3 * kMiB)};
    spec.capBps = 10 * 1024;
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(base, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    FalseFireLimits lim;
    lim.requirePoolWindow = true;
    lim.completeAfterWindow = true;
    lim.requireIdleOverWindow = true;
    // R6775_CAP_DIV=4: the "cap / 4 mid-run" variant (the grant period outgrows w, at C = 1 too).
    lim.capDivisor = std::max(1LL, envInt("R6775_CAP_DIV", 1));
    // At least 120 s: the pools need two credits for their own rate before an idle can exceed w.
    EXPECT_TRUE(runFalseFireCell(sc, std::max(observeMs(840000), 120000LL), lim));
    sc.api().setMaxUploadSpeed(-1);
}
} // namespace
#endif

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_cap10K_C1)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_cap10K_C1___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpCap10K(*this, *this, 1, "FP_cap10K_C1");
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_cap10K_C8)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_cap10K_C8___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpCap10K(*this, *this, 8, "FP_cap10K_C8");
#endif
}

// ---------------------------------------------------------------------------------------------
// FP-10k / FP-128k: uncapped netem 10 kbit/s and 128 kbit/s, 1 file of S = 8 / 29 MiB (PRE = 5 MiB
// plus 3 chunk rounds). The window vs the measured tail drain is logged with every fire.
// ---------------------------------------------------------------------------------------------

#ifndef NDEBUG
namespace
{
void fpSlow(::SdkTest& base,
            const char* cell,
            const char* profile,
            const int conns,
            const std::size_t size)
{
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    // Staging as fpColdTail: uncapped fill with the W_MAX window (else the watchdogs fire while the
    // shaper's queue drains and the fill never ends); the registered window is restored at release.
    spec.fillBps = -1;
    const auto setWindow = [](const std::optional<::mega::dstime> w)
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadAckStallTimeoutDs =
            w ? std::function<void(::mega::dstime&)>(
                    [v = *w](::mega::dstime& x)
                    {
                        x = v;
                    }) :
                nullptr;
    };
    setWindow(static_cast<::mega::dstime>(kWMaxMs / 100));
    auto stagingWindowGuard = ::mega::makeScopedDestructor(
        [setWindow]()
        {
            setWindow(std::nullopt);
        });
    spec.beforeRelease = [setWindow]()
    {
        setWindow(ackStallLongVariant() ? std::nullopt : std::optional(ackStallW0Ds()));
    };
    spec.roles = {restored("A", SizeRole::Big, size, 5 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(base, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    (void)profile;
    FalseFireLimits lim;
    lim.requirePoolWindow = true;
    const auto t0 = Clock::now();
    EXPECT_TRUE(runFalseFireCell(sc, observeMs(1740000), lim));
    printLine("[R6775_TAIL_DRAIN] cell=" + std::string(cell) + " drainMs=" +
              std::to_string(msSince(t0)) + " completed=" + (sc.completed("A") ? "1" : "0"));
}
} // namespace
#endif

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_10k)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_10k___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("10kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpSlow(*this, "FP_10k", "10kbit", static_cast<int>(envInt("R6775_FP_CONNS", 1)), 8 * kMiB);
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_128k)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_128k___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("128kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpSlow(*this, "FP_128k", "128kbit", static_cast<int>(envInt("R6775_FP_CONNS", 1)), 29 * kMiB);
#endif
}

// ---------------------------------------------------------------------------------------------
// The cold window of a restored pool: FP-128k-coldtail at the product's 45 s window
// (R6775_ACKSTALL_S=45), FP-10k-cold.
// ---------------------------------------------------------------------------------------------

#ifndef NDEBUG
namespace
{
void fpColdTail(::SdkTest& base, const char* cell, const int conns)
{
    if (!ackStallLongVariant())
    {
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "row 70b runs the product's window: R6775_ACKSTALL_S=45");
        return;
    }
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = conns;
    // The 1 MiB chunks start at 4.5 MiB: PRE = 4.5 MiB leaves exactly C of them.
    constexpr std::size_t kPre = 4 * kMiB + 512 * kKiB;
    // The staging session runs on the shaped 128 kbit/s (16 KB/s) link too. Its fill to PRE runs
    // with no app cap: under a cap the capped first-ack watchdog (25 s without a frame or send
    // progress) fires whenever the shaper's queue outlasts it with no next chunk being written. And
    // during the staging the class window is W_MAX (hook), removed right before the release, so
    // the restored upload runs the product's 45 s as registered: the uncapped fill queues more
    // than 45 s at the shaper, the class watchdog would reconnect, and every reconnect re-bases
    // the chunk layout, so the confirmed bytes would step past the 4.5 MiB boundary and PRE would
    // never be met exactly (a fill capped at 2 MB/s or 12 KB/s, or uncapped with the 45 s window,
    // never reached it). With neither, the 4.5 MiB boundary is a credit and the next chunk is
    // still on the way (64 s) when the staging quits.
    spec.fillBps = -1;
    auto clearStagingWindow = []()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
    };
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadAckStallTimeoutDs = [](::mega::dstime& v)
        {
            v = static_cast<::mega::dstime>(kWMaxMs / 100);
        };
    }
    auto stagingWindowGuard = ::mega::makeScopedDestructor(clearStagingWindow);
    spec.beforeRelease = clearStagingWindow;
    spec.roles = {
        restored("A", SizeRole::Big, kPre + static_cast<std::size_t>(conns) * kMiB, kPre)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(base, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runColdTailCell(sc, conns, 900000));
}
} // namespace
#endif

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_128k_coldtail_C1)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_128k_coldtail_C1___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("128kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpColdTail(*this, "FP_128k_coldtail_C1", 1);
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_128k_coldtail_C8)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_128k_coldtail_C8___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("128kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    fpColdTail(*this, "FP_128k_coldtail_C8", 8);
#endif
}

// The staging runs on the shaped link too, so A has no PRE here (the cold phase is the time to
// the first credit; a 5 MiB PRE alone takes about 70 min at 10 kbit/s).
TEST_F(SdkWsUploadPinnedFalseFireTest, FP_10k_cold)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_10k_cold___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("10kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_10k_cold";
    spec.conns = static_cast<int>(envInt("R6775_FP_CONNS", 1));
    spec.roles = {restored("A", SizeRole::Big, 8 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runColdFirstCreditCell(sc, 1500000));
#endif
}

// ---------------------------------------------------------------------------------------------
// FP-1M-share: 1 Mbit/s, restored files in every size class, fresh uploads start mid-run (the
// pinned share drops).
// ---------------------------------------------------------------------------------------------

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_1M_share)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_1M_share___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("1mbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_1M_share";
    spec.conns = 8;
    spec.roles = {restored("A", SizeRole::Big, 24 * kMiB),
                  restored("B", SizeRole::Small, 4 * kMiB),
                  restored("W1", SizeRole::Big, 12 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    // Mid-run share drop: fresh uploads in both classes after a third of the window.
    const long long window = observeMs(840000);
    std::this_thread::sleep_for(Ms(window / 3));
    std::vector<fs::path> extra;
    std::unique_ptr<::mega::MegaNode> root{sc.api().getRootNode()};
    auto options = ::mega::test::wsupload::makeDefaultUploadOptions();
    for (int i = 0; i < 4; ++i)
    {
        const auto p = fs::absolute(
            u8path_compat("r6775_fpshare_" + std::to_string(i) + "_" +
                          std::to_string(Clock::now().time_since_epoch().count()) + ".bin"));
        sdk_test::createRandomFile(p, (i % 2 ? 2 : 8) * kMiB);
        sc.api().startUpload(path_u8string(p), root.get(), nullptr, &options, nullptr);
        extra.push_back(p);
    }
    FalseFireLimits lim;
    EXPECT_TRUE(runFalseFireCell(sc, window - window / 3, lim));
    for (const auto& p: extra)
    {
        std::error_code ignore;
        fs::remove(p, ignore);
    }
#endif
}

// ---------------------------------------------------------------------------------------------
// FP-loss5 / FP-poorRTT: the BENCHMARKS.md profiles, N = 6, C = 8.
// ---------------------------------------------------------------------------------------------

#ifndef NDEBUG
namespace
{
void fpProfile(::SdkTest& base, const char* cell, const FalseFireLimits& lim)
{
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = 8;
    spec.roles = {restored("A", SizeRole::Big, 24 * kMiB),
                  restored("B", SizeRole::Big, 24 * kMiB),
                  restored("C", SizeRole::Big, 16 * kMiB),
                  restored("D", SizeRole::Small, 4 * kMiB),
                  restored("E", SizeRole::Small, 3 * kMiB),
                  restored("G", SizeRole::Small, 2 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(base, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runFalseFireCell(sc, observeMs(840000), lim));
}
} // namespace
#endif

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_loss5)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_loss5___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("loss5");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    // Pinned fires per connection-hour <= the class rate + 0.5 (the class rate of the same run
    // is recorded; the bound uses R6775_FP_CLASS_RATE, the class baseline of the profile).
    FalseFireLimits lim;
    lim.pinnedFiresPerConnHourMax =
        std::strtod(envStr("R6775_FP_CLASS_RATE", "0").c_str(), nullptr) + 0.5;
    fpProfile(*this, "FP_loss5", lim);
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_poorRTT)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_poorRTT___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("poorRTT");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    FalseFireLimits lim;
    fpProfile(*this, "FP_poorRTT", lim);
#endif
}

// ---------------------------------------------------------------------------------------------
// FP-ge-capped: in-app cap 1 Mbit/s + Gilbert-Elliott bursty loss; restored
// files across the classes + fresh files. Pinned fires per 30 min <= 2; 0 invalidations.
// ---------------------------------------------------------------------------------------------

TEST_F(SdkWsUploadPinnedFalseFireTest, FP_ge_capped)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.FP_ge_capped___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("ge-capped");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = "FP_ge_capped";
    spec.conns = 8;
    spec.roles = {restored("A", SizeRole::Big, 48 * kMiB),
                  restored("B", SizeRole::Big, 32 * kMiB),
                  restored("C", SizeRole::Small, 4 * kMiB),
                  fresh("F1", SizeRole::Big, 32 * kMiB),
                  fresh("F2", SizeRole::Small, 3 * kMiB)};
    spec.expect = {'-', '-', '-', 'G'};
    spec.capBps = 125000;
    StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    const long long window = observeMs(1800000);
    FalseFireLimits lim;
    lim.pinnedFiresMax = static_cast<unsigned>(2 * std::max<long long>(1, window / 1800000));
    EXPECT_TRUE(runFalseFireCell(sc, window, lim));
    sc.api().setMaxUploadSpeed(-1);
#endif
}

// ---------------------------------------------------------------------------------------------
// DET-1M / DET-128k / DET-t0-1M: HOLD_BOTH(absorb=all) on A's tunnels through the relay outside
// the netns, mid-file (or from the first byte); MD against both bounds, MP, MO.
// ---------------------------------------------------------------------------------------------

#ifndef NDEBUG
namespace
{
std::unique_ptr<::sdk_test::ISilentRelay> connectRemoteRelay(std::string& why)
{
#ifdef _WIN32
    why = "the standalone relay is POSIX only";
    return nullptr;
#else
    const std::string path = envStr("R6775_RELAY_CTL");
    if (path.empty())
    {
        why = "R6775_RELAY_CTL is not set";
        return nullptr;
    }
    auto c = std::make_unique<::sdk_test::SilentRelayControlClient>(path);
    if (!c->connected() || !c->ping())
    {
        why = "no silent_relay at " + path;
        return nullptr;
    }
    return c;
#endif
}

void detection(SdkWsUploadPinnedFalseFireTest& t,
               ::SdkTest& base,
               std::unique_ptr<::sdk_test::ISilentRelay>& holder,
               const char* cell,
               const bool atFirstByte,
               const std::set<std::string>& rateSrc,
               const long long capMs,
               const std::size_t f1Size = 32 * kMiB)
{
    (void)t;
    std::string why;
    holder = connectRemoteRelay(why);
    if (!holder)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged, why);
    }
    ScopedAckStallWindow ackWindow;
    ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = 8;
    spec.roles = {restored("A", SizeRole::Big, atFirstByte ? 24 * kMiB : 6 * kMiB),
                  restored("B", SizeRole::Small, 4 * kMiB),
                  fresh("F1", SizeRole::Big, f1Size)};
    SilenceSpec s;
    s.target = "A";
    s.kind = Silence::Relay;
    s.relay = relayArm(::sdk_test::RelayMode::HoldBoth, ::sdk_test::kRelayAbsorbAll);
    s.healOnFire = true;
    s.at = atFirstByte ? ArmAt::BeforeRelease : ArmAt::FirstCredit;
    spec.silences = {s};
    spec.useRelay = true;
    spec.expect = {'-', '-', '-', 'G'};
    StallScenario sc(base, spec, nullptr, holder.get());
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runDetectionCell(sc, rateSrc, capMs));
}
} // namespace
#endif

TEST_F(SdkWsUploadPinnedFalseFireTest, DET_1M)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.DET_1M___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("1mbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    detection(*this, *this, mRemote, "DET_1M", false, {}, 1700000);
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, DET_128k)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.DET_128k___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("128kbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    // F1 (the fresh sibling in A's class sharing the link) at 6 MiB, not 32: A + B + F1 = 16 MiB
    // is 1049 s at 16 kB/s, under half of the shortest window from the release to the end of the
    // finish wait (W_MAX 600 s + 1700 s); 42 MiB (2750 s) left A and F1 unfinished.
    detection(*this, *this, mRemote, "DET_128k", false, {}, 1700000, 6 * kMiB);
#endif
}

TEST_F(SdkWsUploadPinnedFalseFireTest, DET_t0_1M)
{
    LOG_info << "___TEST SdkWsUploadPinnedFalseFireTest.DET_t0_1M___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    CELLSB_REQUIRE_SHAPING("1mbit");
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    // Silent from A's first byte while siblings upload: MD via rateSrc=engine, or hist once the
    // siblings finished more than W0 before the fire (w >= 2 x A's 24 MiB at the engine's rate).
    detection(*this, *this, mRemote, "DET_t0_1M", true, {"engine", "hist"}, 840000);
#endif
}
