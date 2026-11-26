/**
 * @file WsRestoreCellsB.h
 * @brief SDK-6775 helpers of the silent-server, watchdog and false-fire cells
 *        (SdkWsUploadPinnedStallTest, SdkWsUploadPinnedFalseFireTest).
 *
 *  - Registered expectations per arm (R6775_ARM = a0 | a0r | a1 | a2m | a2 and the removal or
 *    variant arms a2-S1 | a2-S3 | a2-R6-4 | a2-R6-5 | a2-FB-05 | a2-turn0 | a2-R64 | a2-RC6 |
 *    a2-stuck; default a2: the
 *    candidate MR CI runs) and the verdict line. A cell computes the same criteria on every arm;
 * only the expected outcome is looked up. The outcome is GREEN (every oracle held), RED (the
 *    registered RED signature held) or RED_OTHER (neither: never the registered outcome).
 *  - The ack-stall window: the CI cells shorten it to 5 s through onWsUploadAckStallTimeoutDs;
 *    R6775_ACKSTALL_S=45 runs the long variant with no hook (the product's 45 s).
 *  - StallEvents: the WS observers (connection open/close, ack-stall fire, pinned invalidation,
 *    admission release, handshakes, tail/shortfall recoveries, credits per file), each with a
 *    steady-clock stamp.
 *  - The pool-rate gate (ArmAt::PoolRate): a restored target is silenced once its own pool rate
 *    is known, so its window describes the link (a relaunched engine has no rate history).
 *  - RelayTargeting: the REAL cells' per-tunnel arming. Every connection of a target URL is armed
 *    synchronously from the connection-open observer, connections already open are armed from
 *    their E1 ports, and every SDK-side close drops its tunnel (the relay never replays absorbed
 *    bytes of a dead connection).
 *  - Restore staging through RestoreDriver (WsRestoreStaging.h): the relaunch can route the
 *    restored session through a relay first.
 *  - E1History: E1 sampled every 200 ms (and a [WSG] census line every second).
 *  - Oracles MF, MR, MP, MQ and MD over those records; MO / RO through RestartOracle.
 *
 * Debug (test hooks) builds with MEGA_USE_WSUPLOAD only.
 */

#pragma once

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)

#include "../stdfs.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/SilentRelay.h"
#include "wsupload/headers/WsRestoreHarness.h"
#include "wsupload/headers/WsRestoreStaging.h"
#include "wsupload/headers/WsUploadTestHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// Extended-local cells need R6775_EXTENDED=1.
#define WS_CELLSB_REQUIRE_EXTENDED() \
    if (!::mega::test::wsupload::restore::extendedAllowed()) \
    GTEST_SKIP() << "extended-local: set R6775_EXTENDED=1"

namespace mega::test::wsupload::restore::cellsb
{

using Ms = std::chrono::milliseconds;

inline constexpr std::size_t kKiB = 1024;

// ---------------------------------------------------------------------------------------------
// Environment, arms, verdicts
// ---------------------------------------------------------------------------------------------

inline long long msBetween(const Clock::time_point a, const Clock::time_point b)
{
    return static_cast<long long>(std::chrono::duration_cast<Ms>(b - a).count());
}

// Pointer text as the SDK logs a pointer (`<< ptr`), for matching "[conn = ...]" fields.
inline std::string ptrText(const void* p)
{
    std::ostringstream os;
    os << p;
    return os.str();
}

// Registered outcome per arm: 'R' RED_AS_REGISTERED, 'G' PASS, 'S' PASS with a
// residual recorded, '-' not registered (RECORDED, no verdict).
struct Expect
{
    char a0 = '-';
    char a1 = '-';
    char a2m = '-';
    char a2 = '-';
    // The three-arm proofs: a2 without one fix hunk (the staging term of the stall clock, the
    // void check at the honour site).
    char a2noS1 = '-';
    char a2noS3 = '-';
    // a2 with the honour's flag cleared before its read; without the freeze term of the episode
    // step; with the flag cleared before the honour's close; with the turn limit off (the runner
    // sets the hook to 0).
    char a2noR64 = '-';
    char a2noR65 = '-';
    char a2noFB05 = '-';
    char a2turn0 = '-';
    // The old release condition (a2-R64), no unhonoured-fire release (a2-RC6), no send-stuck
    // yield (a2-stuck).
    char a2noRev64 = '-';
    char a2noRC6 = '-';
    char a2noStuck = '-';
    // r67d: no stall-fire rate for the connections it left (a2-RAF); no kick wake (a2-B1).
    char a2noRAF = '-';
    char a2noB1 = '-';

    char at(const Arm a) const
    {
        switch (a)
        {
            case Arm::A0:
            case Arm::A0r:
                return a0;
            case Arm::A1:
                return a1;
            case Arm::A2m:
                return a2m;
            case Arm::A2:
                return a2;
            case Arm::A2noS1:
                return a2noS1;
            case Arm::A2noS3:
                return a2noS3;
            case Arm::A2noR64:
                return a2noR64;
            case Arm::A2noR65:
                return a2noR65;
            case Arm::A2noFB05:
                return a2noFB05;
            case Arm::A2Turn0:
                return a2turn0;
            case Arm::A2noRev64:
                return a2noRev64;
            case Arm::A2noRC6:
                return a2noRC6;
            case Arm::A2noStuck:
                return a2noStuck;
            case Arm::A2noRAF:
                return a2noRAF;
            case Arm::A2noB1:
                return a2noB1;
        }
        return '-';
    }
};

enum class Outcome
{
    Green, // every oracle held
    Red, // the registered RED signature held
    RedOther, // neither: a failure that is not the registered signature
};

inline const char* outcomeName(const Outcome o)
{
    switch (o)
    {
        case Outcome::Green:
            return "green";
        case Outcome::Red:
            return "red";
        case Outcome::RedOther:
            return "red_other";
    }
    return "?";
}

// Prints the verdict line; true when the outcome is the registered one (PASS,
// RED_AS_REGISTERED, PASS with residual) or nothing is registered for the arm (RECORDED).
inline bool reportVerdict(const std::string& cell,
                          const Expect& e,
                          const Outcome outcome,
                          const std::string& detail)
{
    const Arm arm = declaredArm();
    const char x = e.at(arm);
    const std::string d = std::string("arm=") + armName(arm) + " observed=" + outcomeName(outcome) +
                          (detail.empty() ? "" : " " + detail);
    if (x == '-')
    {
        printLine("[R6775_VERDICT] cell=" + cell + " verdict=RECORDED " + d);
        return true;
    }
    VerdictClass v = VerdictClass::UnexpectedRed;
    if (x == 'R')
    {
        v = outcome == Outcome::Green ? VerdictClass::UnexpectedGreen :
            outcome == Outcome::Red   ? VerdictClass::RedAsRegistered :
                                        VerdictClass::UnexpectedRed;
    }
    else
    {
        v = outcome == Outcome::Green ? VerdictClass::Pass : VerdictClass::UnexpectedRed;
    }
    logVerdict(cell, v, d + (x == 'S' && v == VerdictClass::Pass ? " RESIDUAL_RECORDED" : ""));
    return v == VerdictClass::Pass || v == VerdictClass::RedAsRegistered;
}

// ---------------------------------------------------------------------------------------------
// Ack-stall window (W0)
// ---------------------------------------------------------------------------------------------

// A cell's own W0 in seconds (0: none), set by ScopedAckStallSeconds; read before the
// environment, so no cell calls setenv while the SDK and curl threads run.
inline std::atomic<long long>& ackStallSecondsOverride()
{
    static std::atomic<long long> seconds{0};
    return seconds;
}

// W0 in seconds: the cell's override, else R6775_ACKSTALL_S, else 0 (the 5 s default).
inline long long ackStallSeconds()
{
    const long long o = ackStallSecondsOverride().load();
    return o > 0 ? o : envInt("R6775_ACKSTALL_S", 0);
}

// 45 (R6775_ACKSTALL_S=45 or a cell's override): the long variant (no hook, the product's 45 s);
// any other positive value sets the hook to that many seconds; unset: 5 s.
inline bool ackStallLongVariant()
{
    return ackStallSeconds() == 45;
}

inline dstime ackStallW0Ds()
{
    const long long s = ackStallSeconds();
    return s > 0 ? static_cast<dstime>(s * 10) : 50;
}

inline long long ackStallW0Ms()
{
    return static_cast<long long>(ackStallW0Ds()) * 100;
}

// W_MAX: the longest pinned stall window (kPinWindowMaxDs, 10 min).
inline constexpr long long kWMaxMs = 600000;

class ScopedAckStallWindow
{
public:
    ScopedAckStallWindow()
    {
        if (ackStallLongVariant())
        {
            return;
        }
        const dstime w = ackStallW0Ds();
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadAckStallTimeoutDs = [w](dstime& v)
        {
            v = w;
        };
        mInstalled = true;
    }

    ~ScopedAckStallWindow()
    {
        if (mInstalled)
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
        }
    }

    ScopedAckStallWindow(const ScopedAckStallWindow&) = delete;
    ScopedAckStallWindow& operator=(const ScopedAckStallWindow&) = delete;

private:
    bool mInstalled = false;
};

// A cell's own W0 (seconds) for its lifetime, restoring the previous override after it, so every
// helper that reads W0 sees the cell's window. Process-local (no setenv: not thread-safe once the
// SDK and curl threads run). Construct it before the ScopedAckStallWindow and the scenario.
class ScopedAckStallSeconds
{
public:
    explicit ScopedAckStallSeconds(const long long seconds):
        mOld(ackStallSecondsOverride().exchange(seconds))
    {}

    ~ScopedAckStallSeconds()
    {
        ackStallSecondsOverride().store(mOld);
    }

    ScopedAckStallSeconds(const ScopedAckStallSeconds&) = delete;
    ScopedAckStallSeconds& operator=(const ScopedAckStallSeconds&) = delete;

private:
    long long mOld = 0;
};

// ---------------------------------------------------------------------------------------------
// Log-line fields
// ---------------------------------------------------------------------------------------------

// Value of "key=<v>" (also "[key=<v>]" and "[key = <v>]") in a log line; empty if absent.
inline std::string lineField(const std::string& line, const std::string& key)
{
    for (const std::string& form: {std::string(" ") + key + "=",
                                   std::string("[") + key + "=",
                                   std::string("[") + key + " = "})
    {
        const auto at = line.find(form);
        if (at == std::string::npos)
        {
            continue;
        }
        const auto start = at + form.size();
        auto end = start;
        while (end < line.size() && line[end] != ' ' && line[end] != ']' && line[end] != ',')
        {
            ++end;
        }
        return line.substr(start, end - start);
    }
    return {};
}

inline std::optional<long long> lineFieldInt(const std::string& line, const std::string& key)
{
    const std::string v = lineField(line, key);
    if (v.empty())
    {
        return std::nullopt;
    }
    char* endp = nullptr;
    const long long n = std::strtoll(v.c_str(), &endp, 10);
    if (endp == v.c_str())
    {
        return std::nullopt;
    }
    return n;
}

inline std::optional<double> lineFieldDouble(const std::string& line, const std::string& key)
{
    const std::string v = lineField(line, key);
    if (v.empty())
    {
        return std::nullopt;
    }
    char* endp = nullptr;
    const double d = std::strtod(v.c_str(), &endp);
    if (endp == v.c_str())
    {
        return std::nullopt;
    }
    return d;
}

inline bool lineHasConn(const std::string& line, const std::string& connText)
{
    return !connText.empty() && (line.find("[conn = " + connText + "]") != std::string::npos ||
                                 line.find("[conn=" + connText + "]") != std::string::npos ||
                                 line.find(" conn=" + connText) != std::string::npos ||
                                 line.find("[this = " + connText + "]") != std::string::npos);
}

inline constexpr const char* kL2Marker = "[WsPoolMgr::checkPools] ack-stall:";
// A server distress event (event 5) on a connection; it names the connection "[this = <conn>]".
inline constexpr const char* kDistressMarker = "event == 5 distress";
// L3 only: "[WsStall] invalidate-cancel" (the armed invalidation cancelled) is another line.
inline constexpr const char* kL3Marker = "[WsStall] invalidate urlh=";
inline constexpr const char* kInvalidateCancelMarker = "[WsStall] invalidate-cancel";
inline constexpr const char* kFreezeMarker = "[WsStall] freeze"; // the manager's poll overran
inline constexpr const char* kL8Marker = "upload-completed frame";
// A fire the connection outlived (bytes accepted or a frame received after it): no close.
inline constexpr const char* kVoidMarker = "[WsStall] void";
inline constexpr const char* kL4Marker = "[WsConn] send blocked";
inline constexpr const char* kL7Marker = "reason=unhonoured blockedS=";
inline constexpr const char* kRequeueMarker = "requeue+refund";

// ---------------------------------------------------------------------------------------------
// WS observers
// ---------------------------------------------------------------------------------------------

struct ConnOpen
{
    Clock::time_point t;
    const void* conn = nullptr;
    const void* pool = nullptr;
    std::string url;
    std::string urlh;
    std::uint16_t port = 0;
    bool pinned = false;
};

struct ConnClose
{
    Clock::time_point t;
    const void* conn = nullptr;
    std::string urlh;
    std::uint16_t port = 0;
    std::string reason;
};

struct Fire
{
    Clock::time_point t;
    const void* conn = nullptr;
    const void* pool = nullptr;
    std::string urlh; // of the connection's last open event before the fire
    std::uint16_t port = 0;
};

struct KeyedEvent
{
    Clock::time_point t;
    std::string key; // urlh, url or fileno
    std::string reason;
};

// Installs the WS observers for its lifetime and records every event. The callbacks (set before
// install()) run outside the recorder's lock on the observer's thread: onOpen / onClose on the WS
// worker (uploadMutex released), onFire on the WS manager UNDER uploadMutex (it must not call
// the engine or block), onInvalidated with uploadMutex released, onCredit at an ack site.
class StallEvents
{
public:
    struct Callbacks
    {
        std::function<void(const ConnOpen&)> onOpen;
        std::function<void(const ConnClose&)> onClose;
        std::function<void(const Fire&)> onFire;
        std::function<void(const std::string& /*urlh*/)> onInvalidated;
        std::function<void(std::uint32_t /*fileno*/)> onFirstCredit;
    };

    StallEvents():
        mState(std::make_shared<State>())
    {}

    ~StallEvents()
    {
        uninstall();
    }

    StallEvents(const StallEvents&) = delete;
    StallEvents& operator=(const StallEvents&) = delete;

    void install(Callbacks cb = {})
    {
        {
            std::lock_guard<std::mutex> lk(mState->mutex);
            mState->cb = std::move(cb);
        }
        auto st = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        auto& h = ::mega::globalMegaTestHooks;
        h.onWsConnOpened = [st](const ::mega::WsConnEventForTesting& ev)
        {
            ConnOpen o{Clock::now(), ev.conn, ev.pool, ev.url, ev.urlh, ev.localPort, ev.pinned};
            std::function<void(const ConnOpen&)> fn;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->opens.push_back(o);
                fn = st->cb.onOpen;
                st->inFlight += fn ? 1u : 0u;
            }
            if (fn)
            {
                runCounted(st, fn, o);
            }
        };
        h.onWsConnClosed = [st](const ::mega::WsConnEventForTesting& ev, const char* reason)
        {
            ConnClose c{Clock::now(), ev.conn, ev.urlh, ev.localPort, reason ? reason : ""};
            std::function<void(const ConnClose&)> fn;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->closes.push_back(c);
                fn = st->cb.onClose;
                st->inFlight += fn ? 1u : 0u;
            }
            if (fn)
            {
                runCounted(st, fn, c);
            }
        };
        h.onWsAckStallForceReconnect = [st](::mega::ws::WsConn* conn, ::mega::ws::WsPool* pool)
        {
            Fire f;
            f.t = Clock::now();
            f.conn = conn;
            f.pool = pool;
            std::function<void(const Fire&)> fn;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                for (auto it = st->opens.rbegin(); it != st->opens.rend(); ++it)
                {
                    if (it->conn == f.conn)
                    {
                        f.urlh = it->urlh;
                        f.port = it->port;
                        break;
                    }
                }
                st->fires.push_back(f);
                fn = st->cb.onFire;
                st->inFlight += fn ? 1u : 0u;
            }
            if (fn)
            {
                runCounted(st, fn, f);
            }
        };
        h.onWsPinnedInvalidated = [st](const std::string& urlh, const char* reason)
        {
            std::function<void(const std::string&)> fn;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->invalidations.push_back({Clock::now(), urlh, reason ? reason : ""});
                fn = st->cb.onInvalidated;
                st->inFlight += fn ? 1u : 0u;
            }
            if (fn)
            {
                runCounted(st, fn, urlh);
            }
        };
        h.onWsAdmissionReleased = [st](const std::string& urlh, const char* reason)
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->releases.push_back({Clock::now(), urlh, reason ? reason : ""});
        };
        h.onWsHandshake = [st](const std::string& url, long, std::string&)
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->handshakes.push_back({Clock::now(), url, ""});
            return false;
        };
        h.onWsTailCompletionRecovery = [st](std::uint32_t fileno, ::mega::ws::WsPool*)
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->tails.push_back({Clock::now(), std::to_string(fileno), "tail"});
        };
        h.onWsSilentByteShortfallRecovery = [st](std::uint32_t fileno, ::mega::ws::WsPool*)
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->shortfalls.push_back({Clock::now(), std::to_string(fileno), "shortfall"});
        };
        h.onWsConfirmedMacsQueuedForTesting = [st](std::uint32_t fileno, std::size_t)
        {
            std::function<void(std::uint32_t)> fn;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                const auto now = Clock::now();
                st->lastCredit[fileno] = now;
                st->credits[fileno].push_back(now);
                if (!st->firstCredit.count(fileno))
                {
                    st->firstCredit[fileno] = now;
                    fn = st->cb.onFirstCredit;
                    st->inFlight += fn ? 1u : 0u;
                }
            }
            if (fn)
            {
                runCounted(st, fn, fileno);
            }
        };
        mInstalled = true;
    }

    void uninstall()
    {
        if (!mInstalled)
        {
            return;
        }
        mInstalled = false;
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            auto& h = ::mega::globalMegaTestHooks;
            h.onWsConnOpened = nullptr;
            h.onWsConnClosed = nullptr;
            h.onWsAckStallForceReconnect = nullptr;
            h.onWsPinnedInvalidated = nullptr;
            h.onWsAdmissionReleased = nullptr;
            h.onWsHandshake = nullptr;
            h.onWsTailCompletionRecovery = nullptr;
            h.onWsSilentByteShortfallRecovery = nullptr;
            h.onWsConfirmedMacsQueuedForTesting = nullptr;
        }
        std::unique_lock<std::mutex> lk(mState->mutex);
        mState->cb = Callbacks{};
        if (!mState->idle.wait_for(lk,
                                   std::chrono::seconds(60),
                                   [this]()
                                   {
                                       return mState->inFlight == 0;
                                   }))
        {
            printLine("[R6775_CLEANUP] a scenario callback was still running after 60 s");
        }
    }

    std::vector<ConnOpen> opens() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->opens;
    }

    std::vector<ConnClose> closes() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->closes;
    }

    std::vector<Fire> fires() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->fires;
    }

    std::vector<Fire> firesOf(const std::string& urlh) const
    {
        std::vector<Fire> out;
        for (const auto& f: fires())
        {
            if (f.urlh == urlh)
            {
                out.push_back(f);
            }
        }
        return out;
    }

    std::vector<KeyedEvent> invalidations() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->invalidations;
    }

    std::vector<KeyedEvent> invalidationsOf(const std::string& urlh) const
    {
        std::vector<KeyedEvent> out;
        for (const auto& e: invalidations())
        {
            if (e.key == urlh)
            {
                out.push_back(e);
            }
        }
        return out;
    }

    std::vector<KeyedEvent> releases() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->releases;
    }

    std::vector<KeyedEvent> handshakes() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->handshakes;
    }

    // Handshakes to `url` in [from, to).
    unsigned handshakesTo(const std::string& url,
                          const Clock::time_point from = Clock::time_point{},
                          const Clock::time_point to = (Clock::time_point::max)()) const
    {
        unsigned n = 0;
        for (const auto& h: handshakes())
        {
            n += (h.key == url && h.t >= from && h.t < to) ? 1u : 0u;
        }
        return n;
    }

    std::vector<KeyedEvent> tails() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->tails;
    }

    std::vector<KeyedEvent> shortfalls() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->shortfalls;
    }

    std::optional<Clock::time_point> firstCredit(const std::uint32_t fileno) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->firstCredit.find(fileno);
        return it == mState->firstCredit.end() ? std::nullopt :
                                                 std::optional<Clock::time_point>(it->second);
    }

    std::optional<Clock::time_point> lastCredit(const std::uint32_t fileno) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->lastCredit.find(fileno);
        return it == mState->lastCredit.end() ? std::nullopt :
                                                std::optional<Clock::time_point>(it->second);
    }

    // The first credit of any file at or after `since` (the engine's first credit of a session).
    std::optional<Clock::time_point> firstCreditSince(const Clock::time_point since) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        std::optional<Clock::time_point> first;
        for (const auto& entry: mState->credits)
        {
            const auto it = std::lower_bound(entry.second.begin(), entry.second.end(), since);
            if (it != entry.second.end() && (!first || *it < *first))
            {
                first = *it;
            }
        }
        return first;
    }

    // The first and the last credit of `fileno` at or after `since`. A relaunched session numbers
    // its files from 1 again: count from its release.
    std::optional<std::pair<Clock::time_point, Clock::time_point>>
        creditSpan(const std::uint32_t fileno, const Clock::time_point since) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->credits.find(fileno);
        if (it == mState->credits.end())
        {
            return std::nullopt;
        }
        const auto first = std::lower_bound(it->second.begin(), it->second.end(), since);
        if (first == it->second.end())
        {
            return std::nullopt;
        }
        return std::make_pair(*first, it->second.back());
    }

    // The credits of `fileno` at or after `since`.
    std::size_t creditCount(const std::uint32_t fileno, const Clock::time_point since) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->credits.find(fileno);
        if (it == mState->credits.end())
        {
            return 0;
        }
        return static_cast<std::size_t>(
            it->second.end() - std::lower_bound(it->second.begin(), it->second.end(), since));
    }

    // Every credit of `fileno`, in time order.
    std::vector<Clock::time_point> creditTimesOf(const std::uint32_t fileno) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->credits.find(fileno);
        return it == mState->credits.end() ? std::vector<Clock::time_point>{} : it->second;
    }

    // The first close of `conn` at or after `from`.
    std::optional<ConnClose> closeOf(const void* conn, const Clock::time_point from) const
    {
        for (const auto& c: closes())
        {
            if (c.conn == conn && c.t >= from)
            {
                return c;
            }
        }
        return std::nullopt;
    }

    // Connections of `urlh` opened in [from, to).
    std::vector<ConnOpen> opensOf(const std::string& urlh,
                                  const Clock::time_point from = Clock::time_point{},
                                  const Clock::time_point to = (Clock::time_point::max)()) const
    {
        std::vector<ConnOpen> out;
        for (const auto& o: opens())
        {
            if (o.urlh == urlh && o.t >= from && o.t < to)
            {
                out.push_back(o);
            }
        }
        return out;
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        Callbacks cb;
        std::vector<ConnOpen> opens;
        std::vector<ConnClose> closes;
        std::vector<Fire> fires;
        std::vector<KeyedEvent> invalidations;
        std::vector<KeyedEvent> releases;
        std::vector<KeyedEvent> handshakes;
        std::vector<KeyedEvent> tails;
        std::vector<KeyedEvent> shortfalls;
        std::map<std::uint32_t, Clock::time_point> firstCredit;
        std::map<std::uint32_t, Clock::time_point> lastCredit;
        std::map<std::uint32_t, std::vector<Clock::time_point>> credits; // in time order
        unsigned inFlight = 0;
        std::condition_variable idle;
    };

    // Runs a scenario callback that was copied (and counted in st->inFlight) under st->mutex.
    template<class Fn, class Arg>
    static void runCounted(const std::shared_ptr<State>& st, const Fn& fn, const Arg& arg)
    {
        // Decrements on every exit, a throwing callback included.
        struct Done
        {
            const std::shared_ptr<State>& st;

            ~Done()
            {
                {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    --st->inFlight;
                }
                st->idle.notify_all();
            }
        } done{st};

        fn(arg);
    }

    std::shared_ptr<State> mState;
    bool mInstalled = false;
};

// HEALED_EARLY, ramp-aware: the opens of a silenced URL in (engaged, until) that can refill its
// silence. A seam's baseline is per WsConn object and arm generation, so a reconnect of the same
// object refills nothing; only a new object gets a fresh allowance. An open is a heal iff its
// connection identity already opened since the release (a reconnect, or a re-created object at a
// recycled address), or `conns` distinct identities of the URL had already opened before it. The
// first `conns` identities are the pool's admission ramp, never a heal however slow their
// handshakes (and the cold-start cap may stagger them past the engagement). The ramp-or-heal
// decision uses no time; only the detection window (engaged, until) does, and `engaged` is the
// E1 sampler's stamp. `opens`: the URL's opens in the order recorded; the ones before
// `releasedAt` (session 1) are not counted.
inline std::vector<ConnOpen> healOpens(const std::vector<ConnOpen>& opens,
                                       const Clock::time_point releasedAt,
                                       const Clock::time_point engaged,
                                       const Clock::time_point until,
                                       const std::size_t conns)
{
    std::vector<ConnOpen> out;
    std::set<const void*> seen;
    for (const auto& o: opens)
    {
        if (o.t < releasedAt)
        {
            continue;
        }
        const bool heal = seen.count(o.conn) > 0 || seen.size() >= conns;
        if (heal && o.t > engaged && o.t < until)
        {
            out.push_back(o);
        }
        seen.insert(o.conn);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// URL seams (BH-U / CONN1 / BLOCK-U / SW-U)
// ---------------------------------------------------------------------------------------------

inline void armUrlSeam(const std::string& url,
                       const ::mega::WsUrlSeamHook::Mode mode,
                       const std::uint64_t param,
                       const unsigned connLimit,
                       const bool healOnFire)
{
    ::mega::globalMegaTestHooks.wsUrlSeamHook.arm(url, mode, param, connLimit, healOnFire);
}

inline void healUrlSeam(const std::string& url)
{
    ::mega::globalMegaTestHooks.wsUrlSeamHook.heal(url);
}

inline ::mega::WsUrlSeamHook::Stats urlSeamStats(const std::string& url)
{
    return ::mega::globalMegaTestHooks.wsUrlSeamHook.stats(url);
}

// ---------------------------------------------------------------------------------------------
// Relay targeting (REAL cells)
// ---------------------------------------------------------------------------------------------

class RelayTargeting
{
public:
    explicit RelayTargeting(::sdk_test::ISilentRelay& relay):
        mRelay(relay)
    {}

    RelayTargeting(const RelayTargeting&) = delete;
    RelayTargeting& operator=(const RelayTargeting&) = delete;

    // Every connection of `url` opened from now on is armed with `arm` at its open, until the
    // target is deactivated: by the first ack-stall fire on the URL (healOnFire), by the URL's
    // pinned invalidation, or by deactivate(). With afterHeal, that first fire switches the
    // target to afterHeal instead (the connections opened after it are armed with it).
    void addTarget(const std::string& url,
                   const ::sdk_test::RelayArm arm,
                   const bool healOnFire,
                   const std::optional<::sdk_test::RelayArm> afterHeal = std::nullopt)
    {
        std::lock_guard<std::mutex> g(mMutex);
        Target t;
        t.url = url;
        t.urlh = urlHash8(url);
        t.arm = arm;
        t.healOnFire = healOnFire;
        t.afterHeal = afterHeal;
        t.active = true;
        mTargets[url] = t;
    }

    // Arms the already-open connections of `url` (their E1 ports); arming is idempotent.
    unsigned armOpenPorts(const std::string& url, const std::vector<std::uint16_t>& ports)
    {
        ::sdk_test::RelayArm arm;
        {
            std::lock_guard<std::mutex> g(mMutex);
            const auto it = mTargets.find(url);
            if (it == mTargets.end() || !it->second.active)
            {
                return 0;
            }
            arm = it->second.arm;
        }
        unsigned n = 0;
        for (const auto port: ports)
        {
            n += armPort(url, port, arm) ? 1u : 0u;
        }
        return n;
    }

    // Observer side (worker thread, uploadMutex released): synchronous per-tunnel arming.
    void onOpen(const ConnOpen& o)
    {
        ::sdk_test::RelayArm arm;
        {
            std::lock_guard<std::mutex> g(mMutex);
            const auto it = mTargets.find(o.url);
            if (it == mTargets.end() || !it->second.active || !o.port)
            {
                return;
            }
            arm = it->second.arm;
        }
        (void)armPort(o.url, o.port, arm);
    }

    // Every SDK-side close drops its tunnel: absorbed bytes are discarded, never replayed.
    void onClose(const ConnClose& c)
    {
        if (!c.port)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> g(mMutex);
            mArmedLive.erase(c.port);
        }
        mRelay.dropTunnelByClientPort(c.port);
    }

    // WS manager under uploadMutex: flips flags only.
    void onFire(const Fire& f)
    {
        std::lock_guard<std::mutex> g(mMutex);
        for (auto& [url, t]: mTargets)
        {
            if (t.urlh == f.urlh)
            {
                ++t.fires;
                if (t.healOnFire && t.afterHeal)
                {
                    t.arm = *t.afterHeal;
                    t.afterHeal.reset();
                }
                else if (t.healOnFire)
                {
                    t.active = false;
                }
            }
        }
    }

    void onInvalidated(const std::string& urlh)
    {
        std::lock_guard<std::mutex> g(mMutex);
        for (auto& [url, t]: mTargets)
        {
            if (t.urlh == urlh)
            {
                t.active = false;
            }
        }
    }

    void deactivate(const std::string& url)
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mTargets.find(url);
        if (it != mTargets.end())
        {
            it->second.active = false;
        }
    }

    // A credit observed on an armed port inside a hold (INVALID_HEALED_EARLY in the relay).
    void noteCredit(const std::uint16_t port)
    {
        mRelay.noteCreditOnArmedPort(port);
    }

    std::set<std::uint16_t> armedLivePorts() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mArmedLive;
    }

    unsigned armedCount(const std::string& url) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mTargets.find(url);
        return it == mTargets.end() ? 0u : it->second.armed;
    }

    unsigned armFailures() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mArmFailures;
    }

    // Drops every armed tunnel that is still live (relaunch / teardown: never resume them).
    void dropAllArmed()
    {
        std::set<std::uint16_t> ports;
        {
            std::lock_guard<std::mutex> g(mMutex);
            for (auto& [url, t]: mTargets)
            {
                t.active = false;
            }
            ports.swap(mArmedLive);
        }
        for (const auto p: ports)
        {
            mRelay.dropTunnelByClientPort(p);
        }
    }

    ::sdk_test::ISilentRelay& relay()
    {
        return mRelay;
    }

private:
    struct Target
    {
        std::string url;
        std::string urlh;
        ::sdk_test::RelayArm arm;
        bool healOnFire = false;
        std::optional<::sdk_test::RelayArm> afterHeal;
        bool active = false;
        unsigned armed = 0;
        unsigned fires = 0;
    };

    bool armPort(const std::string& url, const std::uint16_t port, const ::sdk_test::RelayArm arm)
    {
        const bool ok = mRelay.armTunnelByClientPort(port, arm);
        std::lock_guard<std::mutex> g(mMutex);
        if (ok)
        {
            mArmedLive.insert(port);
            const auto it = mTargets.find(url);
            if (it != mTargets.end())
            {
                ++it->second.armed;
            }
        }
        else
        {
            ++mArmFailures;
        }
        return ok;
    }

    ::sdk_test::ISilentRelay& mRelay;
    mutable std::mutex mMutex;
    std::map<std::string, Target> mTargets;
    std::set<std::uint16_t> mArmedLive;
    unsigned mArmFailures = 0;
};

// HOLD_BOTH for a GREEN twin: absorb everything on Windows (a 4 MiB zero window blocks a
// Schannel send there), 4 MiB elsewhere (the send gets AGAIN and the fire is honoured).
inline ::sdk_test::RelayArm holdBothGreenArm()
{
    ::sdk_test::RelayArm a;
    a.mode = ::sdk_test::RelayMode::HoldBoth;
#ifdef _WIN32
    a.absorbBytes = ::sdk_test::kRelayAbsorbAll;
#else
    a.absorbBytes = 4 * kMiB;
#endif
    return a;
}

inline ::sdk_test::RelayArm relayArm(const ::sdk_test::RelayMode mode,
                                     const std::uint64_t absorb = 0)
{
    ::sdk_test::RelayArm a;
    a.mode = mode;
    a.absorbBytes = absorb;
    return a;
}

// Routes api's HTTPS/WSS traffic through the relay (custom proxy) and proves it took effect.
inline bool routeThroughRelay(::mega::MegaApi& api,
                              const std::string& proxyUrl,
                              const std::function<std::size_t()>& tunnelCount,
                              std::string& why)
{
    ::mega::MegaProxy proxy;
    proxy.setProxyType(::mega::MegaProxy::PROXY_CUSTOM);
    proxy.setProxyURL(proxyUrl.c_str());
    ::RequestTracker setProxy(&api);
    api.setProxySettings(&proxy, &setProxy);
    if (setProxy.waitForResult(60) != ::mega::API_OK)
    {
        why = "setProxySettings(" + proxyUrl + ") failed";
        return false;
    }
    if (!tunnelCount)
    {
        return true;
    }
    const std::size_t before = tunnelCount();
    ::RequestTracker probe(&api);
    api.getAccountDetails(&probe);
    (void)probe.waitForResult(60);
    if (!::SdkTest::WaitFor(
            [&tunnelCount, before]()
            {
                return tunnelCount() > before;
            },
            30000))
    {
        why = "no CONNECT tunnel through the relay at " + proxyUrl;
        return false;
    }
    return true;
}

inline void routeDirect(::mega::MegaApi& api)
{
    ::mega::MegaProxy proxy;
    proxy.setProxyType(::mega::MegaProxy::PROXY_NONE);
    ::RequestTracker rt(&api);
    api.setProxySettings(&proxy, &rt);
    (void)rt.waitForResult(60);
}

// Relaunch options of a restored session routed through `proxyUrl` (if any), keeping the
// finishes of the previous session; `tunnelCount` (if any) proves the relay saw the session.
inline RelaunchOptions relayRelaunch(const std::string& proxyUrl,
                                     const std::function<std::size_t()>& tunnelCount)
{
    RelaunchOptions opt;
    opt.keepFinishes = true;
    if (!proxyUrl.empty())
    {
        opt.beforeResume = [proxyUrl](::mega::MegaApi& api)
        {
            std::string why;
            ASSERT_TRUE(routeThroughRelay(api, proxyUrl, {}, why))
                << invalidMessage(InvalidCode::NotEngaged, why);
        };
        if (tunnelCount)
        {
            opt.afterFetch = [tunnelCount](::mega::MegaApi&)
            {
                ASSERT_GT(tunnelCount(), 0u)
                    << invalidMessage(InvalidCode::NotEngaged,
                                      "the relaunched session opened no tunnel through the relay");
            };
        }
    }
    return opt;
}

// ---------------------------------------------------------------------------------------------
// Size classes
// ---------------------------------------------------------------------------------------------

// The E1 bounds, after a forced pool refresh when none are known yet.
inline std::vector<m_off_t> discoverBounds(::mega::MegaApi& api, const int timeoutSeconds = 90)
{
    const auto t0 = Clock::now();
    bool refreshed = false;
    while (msSince(t0) < timeoutSeconds * 1000LL)
    {
        Snapshot s;
        if (fetchRestoreSnapshot(api, s, 10) && s.found && !s.bounds.empty())
        {
            return s.bounds;
        }
        if (!refreshed || msSince(t0) > 30000)
        {
            refreshed = forceRefreshPools(api, 10) || refreshed;
        }
        std::this_thread::sleep_for(Ms(500));
    }
    return {};
}

// Size classes by role. kBig: the class of large files (the first bounded class holding
// `minBig`, else the last); kSmall: the first class (smallest files). Sizes are chosen inside
// the class, 128 KiB away from its edges.
enum class SizeRole
{
    Big,
    Small,
};

inline std::optional<std::size_t> sizeForRole(const std::vector<m_off_t>& bounds,
                                              const SizeRole role,
                                              const std::size_t want)
{
    if (bounds.empty())
    {
        return std::nullopt;
    }
    int cls = 0;
    if (role == SizeRole::Big)
    {
        cls = static_cast<int>(bounds.size()) - 1;
        for (std::size_t i = 0; i < bounds.size(); ++i)
        {
            const m_off_t lo = i == 0 ? 0 : bounds[i - 1];
            const m_off_t hi = bounds[i];
            if ((!hi || static_cast<m_off_t>(want) < hi) && static_cast<m_off_t>(want) >= lo &&
                i > 0)
            {
                cls = static_cast<int>(i);
                break;
            }
        }
    }
    const m_off_t lo = cls == 0 ? 0 : bounds[static_cast<std::size_t>(cls) - 1];
    const m_off_t hi = bounds[static_cast<std::size_t>(cls)];
    m_off_t size = static_cast<m_off_t>(want);
    const m_off_t margin = 128 * 1024;
    if (size < lo + margin)
        size = lo + margin;
    if (hi && size > hi - margin)
        size = hi - margin;
    if (size <= 0 || classOf(bounds, size) != cls)
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(size);
}

// ---------------------------------------------------------------------------------------------
// E1 history (200 ms) + [WSG] census (1 s)
// ---------------------------------------------------------------------------------------------

struct E1Sample
{
    // The client thread's clock right after the engine built the snapshot (never the sampler
    // thread's: its wake-up can lag by a host stall), and right before (`taken`).
    Clock::time_point t;
    Clock::time_point taken;
    Snapshot s;
};

class E1History
{
public:
    E1History(::mega::MegaApi& api, std::string cell, const Ms period = Ms(200)):
        mApi(api),
        mCell(std::move(cell)),
        mPeriod(period)
    {
        mLagForTestingMs = envInt("R6775_E1_LAG_MS", 0);
    }

    ~E1History()
    {
        stop();
    }

    E1History(const E1History&) = delete;
    E1History& operator=(const E1History&) = delete;

    // onSample runs on the sampler thread after each sample is stored.
    void start(std::function<void(const E1Sample&)> onSample = {})
    {
        std::lock_guard<std::mutex> g(mMutex);
        if (mThread.joinable())
        {
            return;
        }
        mOnSample = std::move(onSample);
        mStop = false;
        mThread = std::thread(
            [this]()
            {
                run();
            });
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> g(mMutex);
            mStop = true;
        }
        mCv.notify_all();
        if (mThread.joinable())
        {
            mThread.join();
        }
    }

    std::vector<E1Sample> samples() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mSamples;
    }

    std::optional<E1Sample> last() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        if (mSamples.empty())
        {
            return std::nullopt;
        }
        return mSamples.back();
    }

    // The newest sample taken at or before t.
    std::optional<E1Sample> lastBefore(const Clock::time_point t) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        for (auto it = mSamples.rbegin(); it != mSamples.rend(); ++it)
        {
            if (it->t <= t)
            {
                return *it;
            }
        }
        return std::nullopt;
    }

    unsigned timeouts() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mTimeouts;
    }

    long long lagMaxMs() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mLagMaxMs;
    }

    long long buildMaxMs() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mBuildMaxMs;
    }

    std::size_t count() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mSamples.size();
    }

private:
    void run()
    {
        const auto t0 = Clock::now();
        std::optional<Snapshot> prevCensus;
        auto nextCensus = t0;
        for (bool first = true;; first = false)
        {
            if (!first)
            {
                std::unique_lock<std::mutex> lk(mMutex);
                if (mCv.wait_for(lk,
                                 mPeriod,
                                 [this]()
                                 {
                                     return mStop;
                                 }))
                {
                    return;
                }
            }
            E1Sample smp;
            TimedSnapshot ts;
            const bool ok = fetchRestoreSnapshotTimed(mApi, ts, 3) && ts.s.found;
            // Test knob (proof of the time base): delays every fifth sample on this thread.
            if (mLagForTestingMs > 0 && (mIndex++ % 5) == 2)
            {
                std::this_thread::sleep_for(Ms(mLagForTestingMs));
            }
            const auto woke = Clock::now();
            smp.s = std::move(ts.s);
            smp.taken = ts.before;
            smp.t = ts.after;
            std::function<void(const E1Sample&)> cb;
            {
                std::lock_guard<std::mutex> g(mMutex);
                if (!ok)
                {
                    ++mTimeouts;
                    continue;
                }
                const long long lag = msBetween(smp.t, woke);
                const long long build = msBetween(smp.taken, smp.t);
                mLagMaxMs = lag > mLagMaxMs ? lag : mLagMaxMs;
                mBuildMaxMs = build > mBuildMaxMs ? build : mBuildMaxMs;
                mSamples.push_back(smp);
                cb = mOnSample;
            }
            if (smp.t >= nextCensus)
            {
                nextCensus = smp.t + std::chrono::seconds(1);
                CensusSample c = summariseSnapshot(smp.s, prevCensus ? &*prevCensus : nullptr);
                c.tMs = msBetween(t0, smp.t);
                printLine(formatCensus(mCell, c));
                prevCensus = smp.s;
            }
            if (cb)
            {
                cb(smp);
            }
        }
    }

    ::mega::MegaApi& mApi;
    std::string mCell;
    Ms mPeriod;
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    bool mStop = false;
    std::thread mThread;
    std::vector<E1Sample> mSamples;
    std::function<void(const E1Sample&)> mOnSample;
    unsigned mTimeouts = 0;
    long long mLagForTestingMs = 0;
    unsigned mIndex = 0;
    long long mLagMaxMs = 0;
    long long mBuildMaxMs = 0;
};

inline const Snapshot::Pool* poolOfUrlh(const Snapshot& s,
                                        const std::string& urlh,
                                        const bool pinned)
{
    const Snapshot::Pool* retiring = nullptr;
    for (const auto& p: s.pools)
    {
        if (p.urlh == urlh && p.pinned == pinned)
        {
            if (!p.retiring)
            {
                return &p;
            }
            retiring = &p;
        }
    }
    return retiring;
}

inline const Snapshot::Conn* connByPort(const Snapshot::Pool& p, const std::uint16_t port)
{
    for (const auto& c: p.conns)
    {
        if (c.localPort == port)
        {
            return &c;
        }
    }
    return nullptr;
}

inline std::vector<std::uint16_t> openPortsOf(const Snapshot& s, const std::string& urlh)
{
    std::vector<std::uint16_t> out;
    for (const auto& p: s.pools)
    {
        if (p.urlh != urlh)
        {
            continue;
        }
        for (const auto& c: p.conns)
        {
            if (c.readyState == 1 && c.localPort)
            {
                out.push_back(c.localPort);
            }
        }
    }
    return out;
}

// A class (non-pinned, non-retiring) pool with this URL (INVALID_SAME_POOL for a pinned target).
inline bool classPoolHasUrl(const Snapshot& s, const std::string& urlh)
{
    for (const auto& p: s.pools)
    {
        if (!p.pinned && !p.retiring && p.urlh == urlh)
        {
            return true;
        }
    }
    return false;
}

// The pool a file of `tag` is bound to (urlh) in this snapshot; empty if unbound.
inline std::string boundUrlhOfTag(const Snapshot& s, const int tag)
{
    const auto* f = findFileByTag(s, tag);
    return f && f->bound ? f->urlh : std::string{};
}

// Stamp (absolute) of an E1 age in ds taken at sample time t; nullopt for -1.
inline std::optional<Clock::time_point> stampOf(const Clock::time_point t, const dstime ageDs)
{
    if (ageDs < 0)
    {
        return std::nullopt;
    }
    return t - Ms(static_cast<long long>(ageDs) * 100);
}

// The interval that contains the true time of an E1 age: the engine read its clock between
// smp.taken and smp.t, and both the stamp and that clock are floored to a decisecond. A check
// that flags "newer than X" uses stampLower; "older than X" uses stampUpper. A slow sample only
// widens the interval.
inline std::optional<Clock::time_point> stampLower(const E1Sample& smp, const dstime ageDs)
{
    if (ageDs < 0)
    {
        return std::nullopt;
    }
    return smp.taken - Ms((static_cast<long long>(ageDs) + 1) * 100);
}

inline std::optional<Clock::time_point> stampUpper(const E1Sample& smp, const dstime ageDs)
{
    if (ageDs < 0)
    {
        return std::nullopt;
    }
    return smp.t - Ms((static_cast<long long>(ageDs) - 1) * 100);
}

// The freeze backstop of the manager-freeze cells, as a pure function of the E1 samples and the
// credit times of the frozen file. `refAt` is the settled sample the first hold was sized from
// (it must be one of `samples`); the window is (refAt, until].
//  - credits: credits in (refAt, until] (anything credited earlier is in the Bout and the rate
//    the hold was sized from);
//  - stamps: connections of `urlh` that read a frame in the window, each proven by two samples:
//    a connection of the reference sample whose open stamp did not move, with an inbound stamp
//    provably newer (stampLower) than its reference stamp (stampUpper); or a connection opened
//    since the reference sample, whose inbound stamp is >= 2 ds newer than its own open seed in
//    two consecutive samples (both ages come from the same engine clock read; one sample can
//    catch onopen between its stores).
struct FreezeBreach
{
    std::size_t credits = 0;
    unsigned stamps = 0;
    // Non-empty when the stamp term could not judge (stamps is then 0): the reference sample is
    // not among `samples` or shows no pool of `urlh`.
    std::string abstained;
};

inline FreezeBreach freezeBreach(const std::vector<E1Sample>& samples,
                                 const std::string& urlh,
                                 const Clock::time_point refAt,
                                 const Clock::time_point until,
                                 const std::vector<Clock::time_point>& creditTimes)
{
    FreezeBreach r;
    for (const auto t: creditTimes)
    {
        r.credits += t > refAt && t <= until ? 1u : 0u;
    }
    std::map<std::uint16_t, Clock::time_point> refIn; // per port: the latest its stamp can be
    std::map<std::uint16_t, Clock::time_point> refOpened;
    std::map<std::uint16_t, unsigned> moved; // samples that prove a newer inbound stamp
    std::map<std::uint16_t, unsigned> reopenStreak; // consecutive samples: inbound after own open
    std::set<std::uint16_t> breached;
    bool refSeen = false;
    for (const auto& smp: samples)
    {
        const auto* p = smp.t >= refAt && smp.t <= until ? poolOfUrlh(smp.s, urlh, true) : nullptr;
        if (!p)
        {
            continue;
        }
        refSeen = refSeen || smp.t == refAt;
        for (const auto& c: p->conns)
        {
            if (smp.t == refAt)
            {
                if (const auto in = stampUpper(smp, c.lastInboundAgeDs))
                {
                    refIn[c.localPort] = *in;
                }
                if (const auto opened = stampUpper(smp, c.openedAgeDs))
                {
                    refOpened[c.localPort] = *opened;
                }
                continue;
            }
            const auto ri = refIn.find(c.localPort);
            const auto ro = refOpened.find(c.localPort);
            const auto in = stampLower(smp, c.lastInboundAgeDs);
            const auto opened = stampLower(smp, c.openedAgeDs);
            if (ri == refIn.end() || ro == refOpened.end() || (opened && *opened > ro->second))
            {
                // Opened since the reference sample: its own open stamp is the seed.
                const bool after = c.openedAgeDs >= 0 && c.lastInboundAgeDs >= 0 &&
                                   c.openedAgeDs - c.lastInboundAgeDs >= 2;
                auto& streak = reopenStreak[c.localPort];
                streak = after ? streak + 1 : 0;
                if (streak >= 2)
                {
                    breached.insert(c.localPort);
                }
                continue;
            }
            if (in && *in > ri->second && ++moved[c.localPort] >= 2)
            {
                breached.insert(c.localPort);
            }
        }
    }
    r.stamps = refSeen ? static_cast<unsigned>(breached.size()) : 0u;
    if (!refSeen)
    {
        r.abstained = "the reference sample is not among the samples or shows no pool of " + urlh;
    }
    return r;
}

// Arms whose build runs the pinned watchdog (it publishes the pool window in E1 and L2).
inline bool armHasPinnedWatchdog(const Arm a)
{
    return a == Arm::A2 || a == Arm::A2m || a == Arm::A2noS1 || a == Arm::A2noS3 ||
           a == Arm::A2noR64 || a == Arm::A2noR65 || a == Arm::A2noFB05 || a == Arm::A2Turn0 ||
           a == Arm::A2noRev64 || a == Arm::A2noRC6 || a == Arm::A2noStuck || a == Arm::A2noRAF ||
           a == Arm::A2noB1;
}

// The pool-rate gate of a restored target. Until its own pool has a rate, a pinned pool's window
// comes from the engine, the engine history or the floor rate, and a relaunched engine has no
// history: a target silenced at its first credits gets W_MAX (10 min) and no fire comes within a
// cell. Met once the target's credits since `since` (its release) span >= kPoolRateGateSpanMs
// and number >= kPoolRateGateMinCredits (L9: a span of 1 MiB credits is quantised, so the count is
// gated and printed with the rate), and, where the build publishes a pinned window (an arm with
// the pinned watchdog, or a rateSrc on the pool in E1), E1 shows the pool at rateSrc=pool with
// Rp > 0. `state` gets the values seen.
inline constexpr long long kPoolRateGateSpanMs = 2500;
inline constexpr std::size_t kPoolRateGateMinCredits = 3;
// Not met within this time from the release: INVALID_STAGING.
inline constexpr long long kPoolRateGateTimeoutMs = 60000;

inline bool poolRateKnown(const StallEvents& ev,
                          const Snapshot& s,
                          const std::string& urlh,
                          const std::uint32_t fileno,
                          const Clock::time_point since,
                          std::string& state)
{
    const auto span = ev.creditSpan(fileno, since);
    const long long spanMs = span ? msBetween(span->first, span->second) : -1;
    const std::size_t credits = ev.creditCount(fileno, since);
    const auto* p = poolOfUrlh(s, urlh, true);
    const std::string src = p ? p->rateSrc : std::string{};
    const double rp = p ? p->rpBps : 0;
    state = "creditSpanMs=" + std::to_string(spanMs) + " credits=" + std::to_string(credits) +
            " rateSrc=" + (src.empty() ? "-" : src) + " rpBps=" + std::to_string(std::llround(rp));
    const bool needPool = armHasPinnedWatchdog(declaredArm()) || !src.empty();
    return spanMs >= kPoolRateGateSpanMs && credits >= kPoolRateGateMinCredits &&
           (!needPool || (src == "pool" && rp > 0));
}

// The window of a pinned pool with no rate of its own, of the engine or of the engine history
// (rateSrc=floor, or Rp = 0): W_MAX.
inline constexpr long long kColdWindowMs = kWMaxMs;

// The window one E1 sample shows for the pinned pool of `urlh` (the formula of the L2 w):
// clamp(2 Bout / Rp, W0, W_MAX), kColdWindowMs without a rate. Empty where the sample has no
// pinned window for it (no pinned watchdog, or the pool is not watched yet).
inline std::optional<long long> pinnedWindowMs(const Snapshot& s, const std::string& urlh)
{
    const auto* p = poolOfUrlh(s, urlh, true);
    if (!p || p->rateSrc.empty())
    {
        return std::nullopt;
    }
    if (p->rateSrc == "floor" || !(p->rpBps > 0))
    {
        return kColdWindowMs;
    }
    const double ms = 2000.0 * static_cast<double>(p->boutBytes) / p->rpBps;
    return std::clamp(static_cast<long long>(std::min(ms, static_cast<double>(kWMaxMs))),
                      ackStallW0Ms(),
                      kWMaxMs);
}

// E1 rateSrc and window of the pinned pool of `urlh` at every sample in [from, to], run-length
// encoded: "<ms after from>:<rateSrc>/<w>s*<samples>" per run, "-" where a sample shows none.
inline std::string pinnedWindowTimeline(const E1History& e1,
                                        const std::string& urlh,
                                        const Clock::time_point from,
                                        const Clock::time_point to)
{
    std::string out;
    std::string run;
    unsigned n = 0;
    long long runStartMs = 0;
    const auto flush = [&]()
    {
        if (n > 0)
        {
            out += (out.empty() ? "" : ",") + std::to_string(runStartMs) + ":" + run + "*" +
                   std::to_string(n);
        }
    };
    for (const auto& smp: e1.samples())
    {
        if (smp.t < from || smp.t > to)
        {
            continue;
        }
        const auto* p = poolOfUrlh(smp.s, urlh, true);
        const auto w = pinnedWindowMs(smp.s, urlh);
        const std::string key = (p && !p->rateSrc.empty() ? p->rateSrc : std::string("-")) + "/" +
                                (w ? std::to_string(*w / 1000) + "s" : std::string("-"));
        if (n == 0 || key != run)
        {
            flush();
            run = key;
            n = 0;
            runStartMs = msBetween(from, smp.t);
        }
        ++n;
    }
    flush();
    return "[" + out + "]";
}

// The window engagement of a false-fire cell: some E1 sample in [from, to] shows the pinned pool
// of `urlh` at rateSrc=pool with bytes in flight, so 0 fires test the pool's own window, not a
// cold one. Empty where the build publishes no pinned window (no sample shows one and the arm has
// no pinned watchdog): the cell is vacuous there.
inline std::optional<bool> poolWindowEngaged(const E1History& e1,
                                             const std::string& urlh,
                                             const Clock::time_point from,
                                             const Clock::time_point to)
{
    bool published = armHasPinnedWatchdog(declaredArm());
    for (const auto& smp: e1.samples())
    {
        if (smp.t < from || smp.t > to)
        {
            continue;
        }
        const auto* p = poolOfUrlh(smp.s, urlh, true);
        if (!p || p->rateSrc.empty())
        {
            continue;
        }
        published = true;
        if (p->rateSrc == "pool" && p->boutBytes > 0)
        {
            return true;
        }
    }
    return published ? std::optional<bool>(false) : std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Oracles
// ---------------------------------------------------------------------------------------------

struct OracleResult
{
    bool ok = false;
    std::string detail;
};

inline std::string joinFailures(const std::vector<std::string>& v)
{
    std::string out;
    for (const auto& s: v)
    {
        out += (out.empty() ? "" : "; ") + s;
    }
    return out;
}

// One fire evaluated against MF (07 §4): window, honoured close, recomputed w.
struct FireCheck
{
    Fire fire;
    bool windowOk = false;
    bool honoured = false;
    long long tRefToFireMs = -1; // t_f - t_ref
    long long wMs = -1; // the window used (L2 w, else W0)
    long long wRecomputedMs = -1; // pool gate: recomputed from the L2 Bout / Rp
    long long l2AgeDs = -1; // L2 age (c1+)
    long long closeAfterMs = -1;
    bool voided = false; // a void line for X <= 2 s after the fire (no close: MR n/a)
    long long voidAfterMs = -1;
    long long l2StagedDs = -1; // L2 staged= (c1+): age of X's oldest chunk in flight
    long long inflightB = -1; // L2 inflightB, else E1 bytes in flight of X before the fire
    std::string l2;
    std::string rateSrc;
    long long lastAcceptToFireMs = -1;
    std::string why;
};

inline std::optional<ScopedWsCellLogEcho::KeygenLine> findL2(const ScopedWsCellLogEcho& echo,
                                                             const Fire& f,
                                                             const Clock::time_point since)
{
    const std::string connText = ptrText(f.conn);
    std::optional<ScopedWsCellLogEcho::KeygenLine> best;
    for (const auto& l: echo.lines(kL2Marker, since))
    {
        if (!lineHasConn(l.text, connText))
        {
            continue;
        }
        const long long d = std::llabs(msBetween(f.t, l.when));
        if (d <= 2000 && (!best || d < std::llabs(msBetween(f.t, best->when))))
        {
            best = l;
        }
    }
    return best;
}

// pinnedGate: the pool gate (P's newest inbound); else the engine gate (every pool's newest).
inline FireCheck checkFire(const Fire& f,
                           const E1History& e1,
                           const StallEvents& ev,
                           const ScopedWsCellLogEcho& echo,
                           const Clock::time_point since,
                           const bool pinnedGate)
{
    FireCheck fc;
    fc.fire = f;
    fc.wMs = ackStallW0Ms();
    if (const auto l2 = findL2(echo, f, since))
    {
        fc.l2 = l2->text;
        if (const auto w = lineFieldInt(l2->text, "w"))
        {
            fc.wMs = *w * 100;
        }
        if (const auto b = lineFieldInt(l2->text, "inflightB"))
        {
            fc.inflightB = *b;
        }
        fc.rateSrc = lineField(l2->text, "rateSrc");
        // L2 age = now - max(lastInbound, lastSend, gate stamp) at the fire; a correct fire has
        // age > w (LOG_FORMATS.md L2).
        if (const auto age = lineFieldInt(l2->text, "age"))
        {
            fc.l2AgeDs = *age;
        }
        if (const auto staged = lineFieldInt(l2->text, "staged"))
        {
            fc.l2StagedDs = *staged;
        }
        // The window recomputed from the L2 fields (pool gate): clamp(2 Bout / Rp, W0, W_MAX),
        // W_MAX when Rp = 0; it must match the logged w within 1 s.
        if (!fc.rateSrc.empty() && fc.rateSrc != "class")
        {
            const auto bout = lineFieldDouble(l2->text, "Bout").value_or(0);
            const auto rp = lineFieldDouble(l2->text, "Rp").value_or(0);
            const double w0 = static_cast<double>(ackStallW0Ms());
            const double wMax = static_cast<double>(kWMaxMs);
            double wMs = rp > 0 ? 2000.0 * bout / rp : wMax;
            wMs = wMs < w0 ? w0 : (wMs > wMax ? wMax : wMs);
            fc.wRecomputedMs = static_cast<long long>(wMs);
        }
    }
    const auto smp = e1.lastBefore(f.t);
    if (!smp)
    {
        fc.why = "no E1 sample before the fire";
        return fc;
    }
    std::optional<Clock::time_point> gate;
    std::optional<Clock::time_point> xIn;
    std::optional<Clock::time_point> xSend;
    for (const auto& p: smp->s.pools)
    {
        const bool samePool = p.urlh == f.urlh;
        for (const auto& c: p.conns)
        {
            if (c.readyState != 1)
            {
                continue;
            }
            const auto in = stampOf(smp->t, c.lastInboundAgeDs);
            if (in && (!pinnedGate || samePool) && (!gate || *in > *gate))
            {
                gate = in;
            }
            if (samePool && c.localPort == f.port)
            {
                xIn = in;
                xSend = stampOf(smp->t, c.lastSendAgeDs);
                if (fc.inflightB < 0)
                {
                    fc.inflightB = static_cast<long long>(c.inFlightBytes);
                }
            }
        }
    }
    if (!xIn || !xSend)
    {
        fc.why = "the fired connection was not in the E1 sample before the fire";
        return fc;
    }
    Clock::time_point tRef = *xIn;
    if (*xSend > tRef)
        tRef = *xSend;
    if (gate && *gate > tRef)
        tRef = *gate;
    // The pool gate's clock also runs from the staging of X's oldest chunk in flight (class pools
    // do not use it): from the L2 staged= age at the fire.
    if (pinnedGate && fc.l2StagedDs >= 0 && f.t - Ms(fc.l2StagedDs * 100) > tRef)
        tRef = f.t - Ms(fc.l2StagedDs * 100);
    fc.tRefToFireMs = msBetween(tRef, f.t);
    fc.lastAcceptToFireMs = msBetween(*xSend, f.t);
    // E1 ages are whole ds and the sample may precede the fire by one period.
    constexpr long long kTolMs = 600;
    fc.windowOk = fc.tRefToFireMs + kTolMs >= fc.wMs && fc.tRefToFireMs <= fc.wMs + 3000 + kTolMs &&
                  (fc.wRecomputedMs < 0 || std::llabs(fc.wRecomputedMs - fc.wMs) <= 1000) &&
                  (fc.l2AgeDs < 0 || fc.l2AgeDs * 100 > fc.wMs);
    if (!fc.windowOk)
    {
        fc.why = "t_f - t_ref=" + std::to_string(fc.tRefToFireMs) +
                 "ms outside [w, w+3s], w=" + std::to_string(fc.wMs) +
                 "ms recomputed=" + std::to_string(fc.wRecomputedMs) +
                 "ms l2age=" + std::to_string(fc.l2AgeDs) + "ds";
    }
    if (const auto c = ev.closeOf(f.conn, f.t))
    {
        fc.closeAfterMs = msBetween(f.t, c->t);
        fc.honoured = fc.closeAfterMs <= 2000;
    }
    // A fire whose connection made progress after it is void (no close), e.g. a heal-on-fire seam
    // healed between the worker's flag check and its send: accepted beside a close.
    const std::string connText = ptrText(f.conn);
    for (const auto& l: echo.lines(kVoidMarker, f.t - Ms(100)))
    {
        if (lineHasConn(l.text, connText))
        {
            fc.voidAfterMs = msBetween(f.t, l.when);
            break;
        }
    }
    fc.voided = !fc.honoured && fc.voidAfterMs >= 0 && fc.voidAfterMs <= 2000;
    if (!fc.honoured && !fc.voided && fc.why.empty())
    {
        fc.why = "FIRE_NOT_HONOURED close after " + std::to_string(fc.closeAfterMs) + "ms";
    }
    return fc;
}

// Void lines of the connection `conn` in [from, to].
inline std::size_t voidLinesOf(const ScopedWsCellLogEcho& echo,
                               const void* conn,
                               const Clock::time_point from,
                               const Clock::time_point to)
{
    std::size_t n = 0;
    const std::string connText = ptrText(conn);
    for (const auto& l: echo.lines(kVoidMarker, from))
    {
        n += l.when <= to && lineHasConn(l.text, connText) ? 1u : 0u;
    }
    return n;
}

inline std::string fireCheckText(const FireCheck& fc)
{
    return "port=" + std::to_string(fc.fire.port) +
           " tRef->fire=" + std::to_string(fc.tRefToFireMs) + "ms w=" + std::to_string(fc.wMs) +
           "ms close=" + std::to_string(fc.closeAfterMs) +
           "ms void=" + std::to_string(fc.voidAfterMs) +
           "ms rateSrc=" + (fc.rateSrc.empty() ? "-" : fc.rateSrc);
}

// MR: requeued bytes of X after its fire, > 0 and <= inflightB.
inline OracleResult checkRequeue(const FireCheck& fc,
                                 const StallEvents& ev,
                                 const ScopedWsCellLogEcho& echo)
{
    OracleResult r;
    const std::string connText = ptrText(fc.fire.conn);
    Clock::time_point until = fc.fire.t + std::chrono::seconds(5);
    if (const auto c = ev.closeOf(fc.fire.conn, fc.fire.t))
    {
        // MR window (L7): from the fire until a later connection reuses this one's address (the
        // requeue lines name their connection by it), not close + 2 s: a large in-flight set is
        // requeued over seconds (258 chunks of two connections took about 7 s on a loaded
        // Windows agent, the judged connection's after the other's).
        until = (Clock::time_point::max)();
        for (const auto& o: ev.opens())
        {
            if (o.conn == fc.fire.conn && o.t > c->t && o.t < until)
            {
                until = o.t;
            }
        }
    }
    long long requeued = 0;
    for (const auto& l: echo.lines(kRequeueMarker, fc.fire.t - Ms(100)))
    {
        if (l.when <= until && lineHasConn(l.text, connText))
        {
            requeued += lineFieldInt(l.text, "len").value_or(0);
        }
    }
    r.ok = requeued > 0 && (fc.inflightB < 0 || requeued <= fc.inflightB);
    r.detail =
        "requeued=" + std::to_string(requeued) + " inflightB=" + std::to_string(fc.inflightB);
    return r;
}

// MP: the file's confirmed bytes advance <= t_d + H + 15 s, with no other recovery path since t_f.
// t_d is deadlineFrom's time: f itself, or (r67d, user ruling 2026-11-22) the last of the later
// fires that continued f's stall (sameStall=1): with a per-connection heal, the chunks f requeued
// may be staged again on a connection still left from it and are confirmed only after that
// connection's own fire. H is measured from t_d. graceMs replaces the 15 s (printed as grace=).
inline OracleResult checkProgress(const Fire& f,
                                  const Fire& deadlineFrom,
                                  const int tag,
                                  const std::string& name,
                                  const std::string& url,
                                  const E1History& e1,
                                  const StallEvents& ev,
                                  const TransferRecorder& rec,
                                  const std::string& urlh,
                                  const std::uint32_t fileno,
                                  const std::optional<long long> graceMs = std::nullopt)
{
    OracleResult r;
    // H: the first reconnect handshake to the URL after the fire -> its open.
    long long hMs = 0;
    std::optional<Clock::time_point> hsBegin;
    for (const auto& h: ev.handshakes())
    {
        if (h.key == url && h.t >= deadlineFrom.t)
        {
            hsBegin = h.t;
            break;
        }
    }
    if (hsBegin)
    {
        for (const auto& o: ev.opensOf(urlh, *hsBegin))
        {
            hMs = msBetween(*hsBegin, o.t);
            break;
        }
    }
    const auto deadline = deadlineFrom.t + Ms(hMs + graceMs.value_or(15000));
    m_off_t base = -1;
    std::optional<Clock::time_point> advanced;
    for (const auto& smp: e1.samples())
    {
        const auto* file = findFileByTag(smp.s, tag);
        if (!file)
        {
            continue;
        }
        if (smp.t <= f.t)
        {
            base = file->confirmed;
            continue;
        }
        if (base >= 0 && file->confirmed > base)
        {
            advanced = smp.t;
            break;
        }
    }
    if (!advanced)
    {
        if (const auto fin = rec.finish(name);
            fin && fin->error == ::mega::API_OK && fin->when > f.t)
        {
            advanced = fin->when;
        }
    }
    std::vector<std::string> other;
    const auto windowEnd = advanced ? *advanced : deadline;
    for (const auto& i: ev.invalidations())
    {
        if (i.key == urlh && i.t >= f.t && i.t <= windowEnd)
            other.push_back("invalidation");
    }
    for (const auto& t: ev.tails())
    {
        if (t.key == std::to_string(fileno) && t.t >= f.t && t.t <= windowEnd)
            other.push_back("tail");
    }
    for (const auto& t: ev.shortfalls())
    {
        if (t.key == std::to_string(fileno) && t.t >= f.t && t.t <= windowEnd)
            other.push_back("shortfall");
    }
    for (const auto& t: rec.tempErrors(name))
    {
        if (t.t >= f.t && t.t <= windowEnd)
            other.push_back("onFail(" + t.key + ")");
    }
    r.ok = advanced && *advanced <= deadline && other.empty();
    r.detail = "advanceAfterMs=" +
               (advanced ? std::to_string(msBetween(f.t, *advanced)) : std::string("never")) +
               " H=" + std::to_string(hMs) + "ms" +
               (graceMs ? " grace=" + std::to_string(*graceMs) + "ms" : std::string()) +
               (deadlineFrom.t > f.t ?
                    " mpFrom=+" + std::to_string(msBetween(f.t, deadlineFrom.t)) + "ms" :
                    "") +
               (other.empty() ? "" : " otherRecovery=" + joinFailures(other));
    return r;
}

// MD: fire <= max(t_s, last send-accept, t_ref) + w + 3 s and <= ... + W_MAX + 3 s; rateSrc
// allowed. t_ref is the fire's (checkFire): a server frame on the silent target (a distress
// event, any other frame) restarts the stall clock (t_s is the last server frame).
inline OracleResult checkDetection(const FireCheck& fc,
                                   const Clock::time_point silenceStart,
                                   const std::set<std::string>& allowedRateSrc)
{
    OracleResult r;
    Clock::time_point anchor = silenceStart;
    if (fc.lastAcceptToFireMs >= 0)
    {
        const auto lastAccept = fc.fire.t - Ms(fc.lastAcceptToFireMs);
        if (lastAccept > anchor)
            anchor = lastAccept;
    }
    // The detection bound also runs from the staging of the oldest chunk in flight.
    if (fc.l2StagedDs >= 0 && fc.fire.t - Ms(fc.l2StagedDs * 100) > anchor)
    {
        anchor = fc.fire.t - Ms(fc.l2StagedDs * 100);
    }
    const auto tRef = fc.tRefToFireMs >= 0 ?
                          std::optional<Clock::time_point>(fc.fire.t - Ms(fc.tRefToFireMs)) :
                          std::nullopt;
    if (tRef && *tRef > anchor)
    {
        anchor = *tRef;
    }
    const long long ageMs = msBetween(anchor, fc.fire.t);
    const bool srcOk = allowedRateSrc.empty() || allowedRateSrc.count(fc.rateSrc) > 0;
    r.ok = ageMs <= fc.wMs + 3000 + 600 && ageMs <= kWMaxMs + 3000 + 600 && srcOk;
    r.detail = "anchor->fire=" + std::to_string(ageMs) + "ms w=" + std::to_string(fc.wMs) +
               "ms rateSrc=" + (fc.rateSrc.empty() ? "-" : fc.rateSrc) + " lastAccept-ts=" +
               std::to_string(fc.lastAcceptToFireMs >= 0 ?
                                  msBetween(silenceStart, fc.fire.t - Ms(fc.lastAcceptToFireMs)) :
                                  -1) +
               "ms tRef-ts=" + std::to_string(tRef ? msBetween(silenceStart, *tRef) : -1) + "ms";
    return r;
}

// The time of the first L1 line "[WsAdmit] admit urlh=<urlh>" since `since`: an event time on the
// clock of the handshake and release events (the E1 sampler shows an admission up to a period
// late, more under load, so a sampled time is never compared with an event time).
inline std::optional<Clock::time_point> admitLineAt(const ScopedWsCellLogEcho& echo,
                                                    const std::string& urlh,
                                                    const Clock::time_point since)
{
    const auto ls = echo.lines("[WsAdmit] admit urlh=" + urlh + " ", since);
    return ls.empty() ? std::nullopt : std::optional<Clock::time_point>(ls.front().when);
}

// MQ (one release): the next waiting file of the class is admitted <= 5 s after the release,
// with 0 handshakes to its URL between `since` (the restore's release: the staging session
// handshook every URL) and its admission (its L1 admit line, admitLineAt). `nextUrlh`/`nextUrl`:
// that file's URL; the admission follows the release (a gap below -200 ms, the hook-versus-line
// ordering slack, is a file admitted before the slot was released). The heads per class are judged
// once per cell by checkHeads.
inline OracleResult checkSlotPass(const std::string& releasedUrlh,
                                  const std::string& nextUrlh,
                                  const std::string& nextUrl,
                                  const StallEvents& ev,
                                  const ScopedWsCellLogEcho& echo,
                                  const Clock::time_point since)
{
    OracleResult r;
    std::optional<Clock::time_point> released;
    for (const auto& e: ev.releases())
    {
        if (e.key == releasedUrlh)
        {
            released = e.t;
            break;
        }
    }
    const auto admitted = admitLineAt(echo, nextUrlh, since);
    const unsigned earlyHs = admitted ? ev.handshakesTo(nextUrl, since, *admitted) : 0u;
    const long long gapMs = released && admitted ? msBetween(*released, *admitted) : 0;
    r.ok = released && admitted && gapMs >= -200 && gapMs <= 5000 + 200 && earlyHs == 0;
    r.detail = "release=" + std::string(released ? "yes" : "none") + " admitAfterMs=" +
               (released && admitted ? std::to_string(msBetween(*released, *admitted)) :
                                       std::string("-")) +
               " earlyHandshakes=" + std::to_string(earlyHs);
    return r;
}

// ---------------------------------------------------------------------------------------------
// Heads per class (MQ with the rev 6.4 send-stuck yield; HOLISTIC_stuck_yield §Q4, C1-C8)
// ---------------------------------------------------------------------------------------------

// Sending heads per class: <= 1 admitted restored file + the class pool's fresh head (07 §1.3
// HEADS_PER_CLASS_MAX). A held holder (a yielded URL whose file stays bound to its pool) is not a
// sending head: it is counted apart and bounded by the yields (C3).
inline constexpr unsigned kHeadsPerClassMax = 2;

// One "[WsAdmit] <verb> urlh=..." line of the cell (L1; an L7 has no cls: -1).
struct L1Line
{
    Clock::time_point t;
    std::string verb;
    std::string urlh;
    int cls = -1;
    std::string reason;
    bool sendStuck = false;
};

inline std::vector<L1Line> l1Lines(const ScopedWsCellLogEcho& echo, const Clock::time_point since)
{
    static const std::string kTag = "[WsAdmit] ";
    std::vector<L1Line> out;
    for (const auto& l: echo.lines(kTag, since))
    {
        const std::string rest = l.text.substr(l.text.find(kTag) + kTag.size());
        L1Line x;
        x.t = l.when;
        x.verb = rest.substr(0, rest.find(' '));
        x.urlh = lineField(rest, "urlh");
        x.cls = static_cast<int>(lineFieldInt(rest, "cls").value_or(-1));
        x.reason = lineField(rest, "reason");
        x.sendStuck = rest.find(" sendStuck=1") != std::string::npos;
        if (!x.verb.empty() && !x.urlh.empty() && x.urlh != "-")
        {
            out.push_back(std::move(x));
        }
    }
    return out;
}

// The "no yield" gate of the cells that register no yield (AFreshSameClass, WC2, I1*, G-restore):
// the L1 releases with reason turn, pause or unhonoured since `since`.
inline std::vector<L1Line> yieldReleases(const ScopedWsCellLogEcho& echo,
                                         const Clock::time_point since = {})
{
    std::vector<L1Line> out;
    for (auto& x: l1Lines(echo, since))
    {
        if (x.verb == "release" &&
            (x.reason == "turn" || x.reason == "pause" || x.reason == "unhonoured"))
        {
            out.push_back(std::move(x));
        }
    }
    return out;
}

// "yields=0", or the yields named as such (signature=UNEXPECTED_YIELD), so a yield in a cell that
// registers none is reported as a yield and not as the bound it would breach.
inline std::string yieldGateText(const std::vector<L1Line>& yields)
{
    if (yields.empty())
    {
        return "yields=0";
    }
    std::string s = "signature=UNEXPECTED_YIELD yields=" + std::to_string(yields.size()) + "{";
    for (std::size_t i = 0; i < yields.size() && i < 4; ++i)
    {
        s += (i ? "," : "") + yields[i].reason + (yields[i].sendStuck ? "/sendStuck" : "") + ":" +
             yields[i].urlh;
    }
    return s + "}";
}

// One URL of H: released with a reason the cell allows, from that release to its next admit,
// leave or release.
struct HeldSpan
{
    std::string urlh;
    int cls = -1;
    Clock::time_point from;
    std::optional<Clock::time_point> to;
    bool sendStuck = false;
};

inline std::vector<HeldSpan> heldSpans(const std::vector<L1Line>& l1,
                                       const std::set<std::string>& reasons)
{
    std::vector<HeldSpan> out;
    std::map<std::string, std::size_t> open;
    for (const auto& x: l1)
    {
        if (x.verb != "admit" && x.verb != "leave" && x.verb != "release")
        {
            continue;
        }
        if (const auto it = open.find(x.urlh); it != open.end())
        {
            out[it->second].to = x.t;
            open.erase(it);
        }
        if (x.verb == "release" && reasons.count(x.reason))
        {
            open[x.urlh] = out.size();
            out.push_back(HeldSpan{x.urlh, x.cls, x.t, std::nullopt, x.sendStuck});
        }
    }
    return out;
}

// An E1 sample against a span: the release line may be logged after the snapshot that already
// shows the hold (one E1 period + 500 ms), and a sample is stamped after its fetch returned, so a
// hold may still show right after the admit line (250 ms).
inline constexpr long long kHeldStartTolMs = 200 + 500;
inline constexpr long long kHeldEndTolMs = 250;

inline bool spanCovers(const HeldSpan& h, const Clock::time_point t)
{
    return t + Ms(kHeldStartTolMs) >= h.from && (!h.to || t <= *h.to + Ms(kHeldEndTolMs));
}

inline bool urlHeldAt(const std::vector<HeldSpan>& spans,
                      const std::string& urlh,
                      const Clock::time_point t)
{
    return std::any_of(spans.begin(),
                       spans.end(),
                       [&urlh, t](const HeldSpan& h)
                       {
                           return h.urlh == urlh && spanCovers(h, t);
                       });
}

// max over t of |H_c(t)| per class (event-exact), and of |H(t)| in `total`.
inline std::map<int, unsigned> maxHeldPerClass(const std::vector<HeldSpan>& spans, unsigned& total)
{
    std::map<int, unsigned> out;
    total = 0;
    for (const auto& a: spans)
    {
        std::map<int, unsigned> at;
        unsigned all = 0;
        for (const auto& b: spans)
        {
            if (b.from <= a.from && (!b.to || a.from < *b.to))
            {
                ++at[b.cls];
                ++all;
            }
        }
        for (const auto& [c, n]: at)
        {
            out[c] = std::max(out[c], n);
        }
        total = std::max(total, all);
    }
    return out;
}

// The class a pool's head counts in: its own (class pools; pinned: its file's), else the class
// of a file bound to it (a retiring class pool).
inline int headClassOf(const Snapshot& s, const Snapshot::Pool& p)
{
    if (p.cls >= 0)
    {
        return p.cls;
    }
    for (const auto& f: s.files)
    {
        if (f.bound && f.urlh == p.urlh)
        {
            return f.cls;
        }
    }
    return -1;
}

inline std::uint64_t inFlightOf(const Snapshot::Pool& p)
{
    std::uint64_t b = 0;
    for (const auto& c: p.conns)
    {
        b += c.inFlightBytes;
    }
    return b;
}

// The confirmed bytes of the files on `urlh` (-1: none in the snapshot).
inline long long confirmedOnUrl(const Snapshot& s, const std::string& urlh)
{
    long long c = -1;
    for (const auto& f: s.files)
    {
        if (f.urlh == urlh)
        {
            c = std::max<long long>(c, 0) + static_cast<long long>(f.confirmed);
        }
    }
    return c;
}

// A completed pinned pool keeps its OPEN connections for its D6 grace (<= 7 s) + one sample.
inline constexpr ::mega::dstime kD6GraceDs = 70 + 2;
// One manager pass (the slack of a turn-clock comparison).
inline constexpr long long kManagerPassMs = 1000;

struct HeadsSpec
{
    unsigned conns = 2; // C
    // The release reasons after which a pinned pool may stay a held head (bound file, OPEN
    // connections, not admitted) until the URL's next admit or leave: {"turn"} in the zero-window,
    // pile-up and stuck-reader cells; none elsewhere.
    std::set<std::string> heldReasons;
    std::set<int> freshClasses; // classes with a fresh role (a class pool's head)
    std::set<int> restoredClasses; // classes of the restored roles
    // URLs of the targets blocked inside a send (C7, C8); empty: C7 and C8 do not apply.
    std::set<std::string> stuckUrlhs;
    long long stuckWindowMs = 0; // the send-stuck window (C8)
    int expectedStuckYields = -1; // C8: 'release reason=turn sendStuck=1' lines; -1: not counted
};

// The heads of the cell per class (C1-C8), from the L1 lines, the E1 samples and the engine's
// high-water marks; every failed check names its RED signature.
//  C1 SECOND_ADMISSION: hwmAdmittedPerClass <= 1 and, sampled, <= 1 admitted pinned pool per class.
//  C2 EXTRA_SENDING_HEAD: per sample and class, sending heads (class pools and admitted pinned
//     pools with a file and an OPEN connection) <= 2, of which <= 1 admitted and <= 1 class pool.
//  C3 HELD_HEAD_WITHOUT_RELEASE: per sample, a held head (pinned, not admitted, not retiring, a
//     file and an OPEN connection) is a URL of H; per class, held <= |H_c|.
//  C4 HELD_HEAD_SENDS: while held, its files are held (admission, pause or quota), their confirmed
//     bytes grow by <= the bytes in flight at the release, and its bytes in flight never grow.
//  C5 HEADS_OVER_BOUND (pass-exact): hwmHeadsPerClass <= max_c(fresh_c + 1 + max|H_c|) and
//     hwmPinnedSending <= restored classes + max|H|; fresh_c also counts a class whose restored
//     URL was invalidated (its file restarts on a class pool).
//  C6 UNACCOUNTED_OPEN_POOL / OPEN_OVER_CAP: per sample, a pool with an OPEN connection is a class
//     pool, retiring, admitted, held in H or completed within its D6 grace; a pinned pool has <= C
//     OPEN connections (a class pool <= its loss-boosted target); hwmOpenConnsTotal <= the class
//     pools seen x their cap + C x (2 x restored classes + max|H|).
//  C7 READMITTED_WHILE_BLOCKED: no L1 admit of a sendStuck-yielded URL before its first void; no
//     sample with it admitted and a connection inside a send entered before the yield.
//  C8 HELD_EXCEEDS_YIELDS / YIELD_TOO_FAST / YIELDS_MISSING: sendStuck yields only by stuck
//     targets, <= 1 per URL, the expected number; two in one class >= the window - 1 pass apart.
inline OracleResult checkHeads(const HeadsSpec& spec,
                               const E1History& e1,
                               const ScopedWsCellLogEcho& echo,
                               const Clock::time_point since)
{
    const auto l1 = l1Lines(echo, since);
    const auto spans = heldSpans(l1, spec.heldReasons);
    unsigned maxHeld = 0;
    auto maxHeldC = maxHeldPerClass(spans, maxHeld);
    const auto samples = e1.samples();
    const auto last = e1.last();
    const auto hwm = last ? last->s.hwm : decltype(Snapshot::hwm){};
    // The first evidence of each failed check, in order, and how often it failed.
    std::vector<std::pair<std::string, std::string>> fails;
    std::map<std::string, unsigned> failCount;
    const auto fail = [&fails, &failCount](const std::string& sig, const std::string& what)
    {
        if (failCount[sig]++ == 0)
        {
            fails.emplace_back(sig, what);
        }
    };
    const auto at = [since](const Clock::time_point t)
    {
        return " tMs=" + std::to_string(msBetween(since, t));
    };

    // C1
    unsigned sampledAdmitted = 0;
    for (const auto& smp: samples)
    {
        std::map<int, unsigned> perClass;
        for (const auto& p: smp.s.pools)
        {
            if (p.pinned && p.admitted)
            {
                sampledAdmitted = std::max(sampledAdmitted, ++perClass[p.cls]);
            }
        }
    }
    if (hwm.hwmAdmittedPerClass > 1 || sampledAdmitted > 1)
    {
        fail("SECOND_ADMISSION",
             "hwmAdmittedPerClass=" + std::to_string(hwm.hwmAdmittedPerClass) +
                 " sampledAdmittedPerClass=" + std::to_string(sampledAdmitted));
    }

    // C2, C3, C6 per sample
    unsigned maxSending = 0;
    unsigned maxHeldSeen = 0;
    unsigned classCap = spec.conns;
    std::set<std::string> classPoolsSeen;
    for (const auto& smp: samples)
    {
        const auto& s = smp.s;
        std::map<int, unsigned> sending;
        std::map<int, unsigned> admittedHeads;
        std::map<int, unsigned> classHeads;
        std::map<int, unsigned> held;
        std::map<int, unsigned> allowed;
        for (const auto& h: spans)
        {
            allowed[h.cls] += spanCovers(h, smp.t) ? 1u : 0u;
        }
        for (const auto& p: s.pools)
        {
            const bool head = p.hasUploadingFile && p.openConns > 0;
            const int cls = headClassOf(s, p);
            const bool inH = p.pinned && urlHeldAt(spans, p.urlh, smp.t);
            if (head && !p.pinned)
            {
                ++sending[cls];
                ++classHeads[cls];
            }
            else if (head && p.admitted)
            {
                ++sending[cls];
                ++admittedHeads[cls];
            }
            else if (head && !p.retiring)
            {
                ++held[cls];
                if (!inH)
                {
                    fail("HELD_HEAD_WITHOUT_RELEASE",
                         "urlh=" + p.urlh + " cls=" + std::to_string(cls) + at(smp.t));
                }
            }
            if (p.openConns == 0)
            {
                continue;
            }
            const bool d6Grace = p.pinned && !p.hasLiveReference && p.noReferenceSinceAgeDs >= 0 &&
                                 p.noReferenceSinceAgeDs <= kD6GraceDs;
            if (p.pinned && !p.retiring && !p.admitted && !inH && !d6Grace)
            {
                fail("UNACCOUNTED_OPEN_POOL",
                     "urlh=" + p.urlh + " open=" + std::to_string(p.openConns) +
                         " waiting=" + (p.waiting ? "1" : "0") +
                         " noRefAgeDs=" + std::to_string(p.noReferenceSinceAgeDs) + at(smp.t));
            }
            const unsigned cap = p.pinned ? spec.conns : std::max(spec.conns, p.targetConns);
            if (p.openConns > cap)
            {
                fail("OPEN_OVER_CAP",
                     "urlh=" + p.urlh + " open=" + std::to_string(p.openConns) +
                         " cap=" + std::to_string(cap) + at(smp.t));
            }
            if (!p.pinned)
            {
                classPoolsSeen.insert(p.urlh);
                classCap = std::max(classCap, cap);
            }
        }
        for (const auto& [c, n]: sending)
        {
            maxSending = std::max(maxSending, n);
            if (n > kHeadsPerClassMax || admittedHeads[c] > 1 || classHeads[c] > 1)
            {
                fail("EXTRA_SENDING_HEAD",
                     "cls=" + std::to_string(c) + " sending=" + std::to_string(n) +
                         " admitted=" + std::to_string(admittedHeads[c]) +
                         " classPools=" + std::to_string(classHeads[c]) + at(smp.t));
            }
        }
        for (const auto& [c, n]: held)
        {
            maxHeldSeen = std::max(maxHeldSeen, n);
            if (n > allowed[c])
            {
                fail("HELD_HEAD_WITHOUT_RELEASE",
                     "cls=" + std::to_string(c) + " held=" + std::to_string(n) +
                         " yielded=" + std::to_string(allowed[c]) + at(smp.t));
            }
        }
    }

    // C4
    for (const auto& h: spans)
    {
        const E1Sample* before = nullptr;
        std::uint64_t atRelease = 0;
        for (const auto& smp: samples)
        {
            before = smp.t < h.from ? &smp : before;
            const auto* p = poolOfUrlh(smp.s, h.urlh, true);
            if (p && smp.t + Ms(1000) >= h.from && smp.t <= h.from + Ms(kHeldStartTolMs))
            {
                atRelease = std::max(atRelease, inFlightOf(*p));
            }
        }
        const long long confirmed0 = before ? confirmedOnUrl(before->s, h.urlh) : -1;
        std::optional<std::uint64_t> prevInFlight;
        for (const auto& smp: samples)
        {
            if (smp.t <= h.from + Ms(kHeldStartTolMs) ||
                (h.to && smp.t + Ms(kHeldEndTolMs) >= *h.to))
            {
                continue;
            }
            const auto* p = poolOfUrlh(smp.s, h.urlh, true);
            if (!p || p->admitted)
            {
                continue;
            }
            for (const auto& f: smp.s.files)
            {
                if (f.urlh == h.urlh && !f.admissionHeld && !f.paused && !f.quotaHeld)
                {
                    fail("HELD_HEAD_SENDS",
                         "urlh=" + h.urlh + " fileno=" + std::to_string(f.fileno) + " notHeld" +
                             at(smp.t));
                }
            }
            const long long confirmed = confirmedOnUrl(smp.s, h.urlh);
            if (confirmed0 >= 0 && confirmed >= 0 &&
                confirmed - confirmed0 > static_cast<long long>(atRelease))
            {
                fail("HELD_HEAD_SENDS",
                     "urlh=" + h.urlh +
                         " confirmedGrowth=" + std::to_string(confirmed - confirmed0) +
                         " > inFlightAtRelease=" + std::to_string(atRelease) + at(smp.t));
            }
            const std::uint64_t inFlight = inFlightOf(*p);
            if (prevInFlight && inFlight > *prevInFlight)
            {
                fail("HELD_HEAD_SENDS",
                     "urlh=" + h.urlh + " inFlight " + std::to_string(*prevInFlight) + "->" +
                         std::to_string(inFlight) + at(smp.t));
            }
            prevInFlight = inFlight;
        }
    }

    // C5
    std::set<int> fresh = spec.freshClasses;
    for (const auto& x: l1)
    {
        if (x.verb == "release" && x.cls >= 0 &&
            (x.reason == "invalidate" || x.reason == "age" || x.reason == "fail"))
        {
            fresh.insert(x.cls);
        }
    }
    std::set<int> classes = fresh;
    classes.insert(spec.restoredClasses.begin(), spec.restoredClasses.end());
    for (const auto& kv: maxHeldC)
    {
        classes.insert(kv.first);
    }
    unsigned headsBound = 0;
    for (const int c: classes)
    {
        headsBound = std::max(headsBound, (fresh.count(c) ? 1u : 0u) + 1u + maxHeldC[c]);
    }
    const unsigned restored = static_cast<unsigned>(spec.restoredClasses.size());
    const unsigned pinnedBound = restored + maxHeld;
    if (hwm.hwmHeadsPerClass > headsBound)
    {
        fail("HEADS_OVER_BOUND",
             "hwmHeadsPerClass=" + std::to_string(hwm.hwmHeadsPerClass) + " > " +
                 std::to_string(headsBound));
    }
    if (hwm.hwmPinnedSending > pinnedBound)
    {
        fail("HEADS_OVER_BOUND",
             "hwmPinnedSending=" + std::to_string(hwm.hwmPinnedSending) + " > " +
                 std::to_string(pinnedBound));
    }

    // C6 backstop
    const unsigned openBound = static_cast<unsigned>(classPoolsSeen.size()) * classCap +
                               spec.conns * (2 * restored + maxHeld);
    if (hwm.hwmOpenConnsTotal > openBound)
    {
        fail("OPEN_OVER_CAP",
             "hwmOpenConnsTotal=" + std::to_string(hwm.hwmOpenConnsTotal) + " > " +
                 std::to_string(openBound));
    }

    // C7, C8
    unsigned stuckYields = 0;
    if (!spec.stuckUrlhs.empty())
    {
        const auto voids = echo.lines(kVoidMarker, since);
        std::map<std::string, unsigned> perUrl;
        std::map<int, Clock::time_point> lastInClass;
        for (const auto& h: spans)
        {
            if (!h.sendStuck)
            {
                continue;
            }
            ++stuckYields;
            if (!spec.stuckUrlhs.count(h.urlh) || ++perUrl[h.urlh] > 1)
            {
                fail("HELD_EXCEEDS_YIELDS",
                     "urlh=" + h.urlh + " yields=" + std::to_string(perUrl[h.urlh]) +
                         (spec.stuckUrlhs.count(h.urlh) ? "" : " notATarget") + at(h.from));
            }
            if (const auto it = lastInClass.find(h.cls);
                it != lastInClass.end() &&
                msBetween(it->second, h.from) < spec.stuckWindowMs - kManagerPassMs)
            {
                fail("YIELD_TOO_FAST",
                     "cls=" + std::to_string(h.cls) +
                         " gapMs=" + std::to_string(msBetween(it->second, h.from)) +
                         " windowMs=" + std::to_string(spec.stuckWindowMs) + at(h.from));
            }
            lastInClass[h.cls] = h.from;
            std::optional<Clock::time_point> voided;
            for (const auto& v: voids)
            {
                if (v.when >= h.from && lineField(v.text, "urlh") == h.urlh)
                {
                    voided = v.when;
                    break;
                }
            }
            for (const auto& x: l1)
            {
                if (x.verb == "admit" && x.urlh == h.urlh && x.t > h.from &&
                    (!voided || x.t < *voided))
                {
                    fail("READMITTED_WHILE_BLOCKED", "urlh=" + h.urlh + " (L1)" + at(x.t));
                }
            }
            for (const auto& smp: samples)
            {
                const auto* p = poolOfUrlh(smp.s, h.urlh, true);
                if (!p || !p->admitted || smp.t <= h.from + Ms(kHeldStartTolMs))
                {
                    continue;
                }
                for (const auto& c: p->conns)
                {
                    // Entered before the yield (ds stamps: 300 ms of slack) and still inside.
                    const auto entered = stampOf(smp.t, c.sendEnteredAgeDs);
                    if (entered && *entered + Ms(300) < h.from)
                    {
                        fail("READMITTED_WHILE_BLOCKED",
                             "urlh=" + h.urlh +
                                 " (E1: admitted, in a send since before its yield)" + at(smp.t));
                    }
                }
            }
        }
        if (spec.expectedStuckYields >= 0 &&
            stuckYields > static_cast<unsigned>(spec.expectedStuckYields))
        {
            fail("HELD_EXCEEDS_YIELDS",
                 "sendStuckYields=" + std::to_string(stuckYields) +
                     " > expected=" + std::to_string(spec.expectedStuckYields));
        }
        if (spec.expectedStuckYields >= 0 &&
            stuckYields < static_cast<unsigned>(spec.expectedStuckYields))
        {
            fail("YIELDS_MISSING",
                 "sendStuckYields=" + std::to_string(stuckYields) +
                     " < expected=" + std::to_string(spec.expectedStuckYields));
        }
    }

    OracleResult r;
    r.ok = fails.empty();
    r.detail = "maxSendingPerClass=" + std::to_string(maxSending) +
               " maxHeldPerClass=" + std::to_string(maxHeldSeen) +
               " maxYielded=" + std::to_string(maxHeld) +
               " hwmHeadsPerClass=" + std::to_string(hwm.hwmHeadsPerClass) +
               "<=" + std::to_string(headsBound) +
               " hwmPinnedSending=" + std::to_string(hwm.hwmPinnedSending) +
               "<=" + std::to_string(pinnedBound) +
               " hwmOpenConnsTotal=" + std::to_string(hwm.hwmOpenConnsTotal) +
               "<=" + std::to_string(openBound) +
               (spec.stuckUrlhs.empty() ? std::string() :
                                          " sendStuckYields=" + std::to_string(stuckYields));
    for (const auto& [sig, what]: fails)
    {
        const unsigned n = failCount[sig];
        r.detail +=
            " signature=" + sig + " " + what + (n > 1 ? " (x" + std::to_string(n) + ")" : "");
    }
    return r;
}

// Log lines of the cell containing `marker` since `since`.
inline std::size_t countLines(const ScopedWsCellLogEcho& echo,
                              const char* marker,
                              const Clock::time_point since,
                              const std::string& alsoContains = {})
{
    std::size_t n = 0;
    for (const auto& l: echo.lines(marker, since))
    {
        n += (alsoContains.empty() || l.text.find(alsoContains) != std::string::npos) ? 1u : 0u;
    }
    return n;
}

// ---------------------------------------------------------------------------------------------
// MO over completed files
// ---------------------------------------------------------------------------------------------

struct MoFile
{
    std::string name;
    fs::path path;
    int tag = 0;
    bool restarted = false; // RO applies (restart from 0)
    Clock::time_point restartAt{};
};

// Level 1 on every completed file, level 2 on the first (RestartOracle's downloadCap); RO for
// restarted files; the run-wide checks once. A file that did not complete is a failure unless
// `requireAll` is false (then it is only noted).
inline MoResult verifyFiles(::mega::MegaApi& api,
                            RestartOracle& ro,
                            const TransferRecorder& rec,
                            const std::vector<MoFile>& files,
                            const ScopedWsCellLogEcho* echo,
                            const bool requireAll = true,
                            const bool requireDownload = true)
{
    MoResult r;
    // Files verified here (level 1, and level 2 on the first: the oracle's download cap is 1).
    std::size_t verified = 0;
    for (const auto& f: files)
    {
        const auto fin = rec.finish(f.name);
        if (!fin || fin->error != ::mega::API_OK)
        {
            if (requireAll)
            {
                r.ok = false;
                r.failures.push_back(f.name + " did not complete" +
                                     (fin ? " (error " + std::to_string(fin->error) + ")" : ""));
                (void)ro.integrity().recordMissing(f.path, "not_completed");
            }
            else
            {
                r.notes.push_back(f.name + " not completed (not verified)");
            }
            continue;
        }
        std::unique_ptr<::mega::MegaNode> node{api.getNodeByHandle(fin->node)};
        ++verified;
        if (f.restarted)
        {
            auto v = ro.check(api, f.tag, node.get(), f.path, echo, f.name, f.restartAt);
            if (echo)
            {
                // RO 7 by tag: the dispatch keygen (L6) and the preflight line carry the tag.
                const std::string tag = std::to_string(f.tag);
                const auto l6 = echo->keygenLines("tag=" + tag + " ", f.restartAt);
                const auto kw = echo->keygenLines("[tag=" + tag + "]", f.restartAt);
                if (!l6.empty() || !kw.empty())
                {
                    v.ok = false;
                    v.failures.push_back("RO7 " + std::to_string(l6.size() + kw.size()) +
                                         " keygen line(s) for tag " + tag + " after the restart");
                }
            }
            if (!v.ok)
            {
                r.ok = false;
                for (const auto& x: v.failures)
                {
                    r.failures.push_back(f.name + ": " + x);
                }
            }
            for (const auto& n: v.notes)
            {
                r.notes.push_back(f.name + ": " + n);
            }
        }
        else
        {
            const auto v = ro.integrity().verify(api, node.get(), f.path);
            if (!v.ok)
            {
                r.ok = false;
                r.failures.push_back(f.name + ": integrity " + v.reason);
            }
        }
    }
    // RestartOracle counts only the files it checked itself for RO 6: the files verified
    // through its integrity oracle count as well.
    const auto run = ro.finish();
    for (const auto& x: run.failures)
    {
        if (x.rfind("RO6", 0) == 0 && (verified > 0 || !requireDownload))
        {
            continue;
        }
        r.ok = false;
        r.failures.push_back(x);
    }
    if (verified == 0 && requireDownload)
    {
        r.ok = false;
        r.failures.push_back("RO6 no completed file to verify");
    }
    return r;
}

// ---------------------------------------------------------------------------------------------
// Scenario runner: restored (and fresh) files, silencers, records
// ---------------------------------------------------------------------------------------------

// How a target is silenced.
enum class Silence
{
    SendCap, // BH-U: `param` bytes per connection, then no send (CONN1 with connLimit)
    SendBlock, // BLOCK-U: the worker held inside the send for `param` ms (0 = until healed)
    RecvSwallow, // SW-U: inbound frames discarded
    Relay, // REAL: the relay's per-tunnel arm
    RelayHost, // REAL: every CONNECT to the URL's host starts in `relay`, before TLS (S-pin-hs)
};

// "wss://host/path" -> "host".
inline std::string urlHost(const std::string& url)
{
    const auto start = url.find("://");
    const auto from = start == std::string::npos ? 0 : start + 3;
    const auto end = url.find_first_of("/:", from);
    return url.substr(from, end == std::string::npos ? std::string::npos : end - from);
}

// When the silencer is armed.
enum class ArmAt
{
    BeforeRelease, // before the restore starts (silent from the first open); fresh: at start
    FirstCredit, // after the target's first credit in this session (E1 polled at 25 ms)
    Bound, // fresh files: once E1 shows the file bound to a pool
    Manual, // the cell arms it
    // Restored files: once poolRateKnown (its credits since the release span >= 2.5 s; E1 at
    // rateSrc=pool where the build publishes it). Not met within 60 s of the release, or the file
    // finished first: INVALID_STAGING.
    PoolRate,
};

struct Role
{
    std::string id; // "A", "B", "W1", "F1", ...
    SizeRole sizeRole = SizeRole::Big;
    std::size_t want = 24 * kMiB;
    bool restored = true;
    int group = -1; // restored files of one group share one URL
    bool pauseBeforeQuit = false;
    std::size_t pre = 0; // restored: confirmed bytes before the quit (PRE)
};

// When a seam silence with healOnFire heals: at the target's ack-stall fire (the seam's
// heal-at-fire, on the manager thread), or at the close of a target connection with
// reason=ackstall (the scenario's close observer), so the connection stays silent through the
// honour read whatever the worker's position when the fire lands.
// Close: SendCap and RecvSwallow only (a SendBlock worker sleeps inside curlSend until healed, so
// it never closes: a SendBlock silence heals at the fire), and one connection per target (C = 1):
// the URL heals at its first ack-stall close, so with C > 1 the other fired connections would be
// healed before their own honour reads.
enum class HealAt
{
    Fire,
    Close,
};

struct SilenceSpec
{
    std::string target;
    Silence kind = Silence::SendCap;
    std::uint64_t param = 4 * kMiB;
    unsigned connLimit = 0;
    bool healOnFire = true;
    // Seams (SendCap, SendBlock, RecvSwallow) with healOnFire only; relay silences heal at the
    // fire.
    HealAt healAt = HealAt::Fire;
    // SendCap only: also arm RecvSwallow on the URL (same heal), so the target reads no frame
    // after the arm either (no credit, no inbound stamp, no distress): frozen in both directions.
    bool swallowRecv = false;
    // r67d, with healOnFire: a relay target arms the connections opened after the first fire with
    // relayAfterHeal (else it stops arming them).
    std::optional<::sdk_test::RelayArm> relayAfterHeal;
    ::sdk_test::RelayArm relay{};
    ArmAt at = ArmAt::BeforeRelease;
    // The registered rate sources of the target's window (L2 rateSrc of its fires). A fire at any
    // other source makes the run INVALID_STAGING: its window no longer describes the link the cell
    // built. Empty: not checked.
    std::set<std::string> rateSrc;
    // Arm only once every one of the C connections of the target's pool is OPEN (E1). The gate cap
    // stays until the arm, so a slow handshake costs runway at the cap's rate only. The hold then
    // stops every ack: the target confirms nothing more and each connection stages until its
    // buffers are full, so every connection holds bytes in flight (checked after the fact by the
    // cell's episode-1 gate). INVALID_STAGING when the target finishes, kAllOpenWaitMs pass or its
    // runway drops below C x kHoldFillPerConnB first (the forever cells).
    bool allConnsOpen = false;
};

// The bounded wait of SilenceSpec::allConnsOpen, and what one connection stages under a relay
// hold (10-14 chunks seen; the runway the wait must leave is C times this).
inline constexpr long long kAllOpenWaitMs = 20000;
inline constexpr long long kHoldFillPerConnB = 16LL * 1024 * 1024;

struct ScenarioSpec
{
    std::string cell;
    int conns = 2;
    std::vector<Role> roles;
    std::vector<SilenceSpec> silences;
    bool useRelay = false;
    // The upload-gate (800042) events the cell registers (RestartOracle): exactly this many.
    int expectedGateEvents = 0;
    // In-app upload cap (bytes/s) applied before the restore starts; <= 0: uncapped.
    long long capBps = -1;
    // In-app upload cap (bytes/s) while the staging session fills the restored roles to their PRE;
    // -1: none.
    long long fillBps = 2000000;
    // In-app upload cap (bytes/s) from the release until every ArmAt::PoolRate silence is armed
    // (then capBps again), so the credits of the gate leave the target the bytes its silence
    // needs; <= 0: none.
    long long gateCapBps = -1;
    // Runs on the cell thread after the relaunch, right before the restore is released (e.g. to
    // arm a seam that must see the first read of the restored files).
    std::function<void()> beforeRelease;
    Expect expect;
};

// A file of the scenario as the cell sees it.
struct RoleFile
{
    Role role;
    std::string name;
    fs::path path;
    std::size_t size = 0;
    int cls = -1;
    std::string url; // restored: the hint URL; fresh: the first pool URL it was bound to
    std::string urlh;
    int tag = 0;
    std::uint32_t fileno = 0;
    std::string keyFp1; // session-1 pick (restored)
};

// The runway ledger of a gated SendCap arm (M2b): the bytes the target has not yet handed to curl
// (runwayB = size - confirmed - in flight on its URL's pools) against what the silence lets
// through (needB = C x (param + 2 frames): the cap is checked once before curl_ws_send, which then
// writes the current frame and may go on to the other buffer's frame in the same call; 1 for
// param = 0, a hard cut). A frame is one chunk, at most 1 MiB. gateToArmMs: from the gate met to
// the arm (0 when both happen in the same pass of the arming thread; -1: unknown). Printed only (no
// INVALID): needB counts two frames of overshoot per connection, which SPinForever_Seam_C8
// (8 x 6 MiB of 64 MiB) can miss on a slow gate or a large session-1 PRE while it still fires;
// to be gated once the CI margins per OS are known.
struct RunwayLedger
{
    long long runwayB = 0;
    long long needB = 0;
    long long gateToArmMs = -1;

    std::string text() const
    {
        return "runwayB=" + std::to_string(runwayB) + " needB=" + std::to_string(needB) +
               " runwayMarginB=" + std::to_string(runwayB - needB) +
               " gateToArmMs=" + std::to_string(gateToArmMs);
    }
};

inline constexpr long long kWsFrameMaxBytes = kMiB;

inline RunwayLedger runwayLedger(const Snapshot& s,
                                 const RoleFile& f,
                                 const Snapshot::File& e,
                                 const std::uint64_t param,
                                 const unsigned conns,
                                 const long long gateToArmMs)
{
    std::uint64_t inFlight = 0;
    for (const auto& p: s.pools)
    {
        inFlight += p.urlh == f.urlh ? p.boutBytes : 0;
    }
    RunwayLedger r;
    r.runwayB = static_cast<long long>(f.size) - static_cast<long long>(e.confirmed) -
                static_cast<long long>(inFlight);
    r.needB = param == 0 ? 1 :
                           static_cast<long long>(conns) *
                               (static_cast<long long>(param) + 2 * kWsFrameMaxBytes);
    r.gateToArmMs = gateToArmMs;
    return r;
}

class StallScenario
{
public:
    StallScenario(::SdkTest& t,
                  ScenarioSpec spec,
                  ::sdk_test::SilentRelay* relay = nullptr,
                  ::sdk_test::ISilentRelay* remoteRelay = nullptr):
        mT(t),
        mSpec(std::move(spec)),
        mLocalRelay(relay),
        mRelay(remoteRelay ? remoteRelay : relay),
        mRo(mSpec.cell, ::mega::test::integrity::IntegrityLevel::Download, mSpec.expectedGateEvents)
    {
        // The oracle owns the SDK log output for the MAC-gap watch: the echo comes after it.
        mEcho = std::make_unique<ScopedWsCellLogEcho>(mSpec.cell, /*forwardToMacGapWatch=*/true);
        if (mRelay)
        {
            mTargeting = std::make_unique<RelayTargeting>(*mRelay);
        }
    }

    ~StallScenario()
    {
        cleanup();
    }

    StallScenario(const StallScenario&) = delete;
    StallScenario& operator=(const StallScenario&) = delete;

    // ---- set-up ----

    // Bounds, files, staging (restored roles), quit/relaunch (through the relay if any), C,
    // the before-release silencers, release, validity; then fresh roles start.
    void setUp()
    {
        mEvents.install(callbacks());
        auto& api0 = api();
        mBounds = discoverBounds(api0);
        ASSERT_FALSE(mBounds.empty()) << invalidMessage(InvalidCode::Staging, "no USC bounds");
        std::string bs;
        for (const auto b: mBounds)
        {
            bs += (bs.empty() ? "" : ",") + std::to_string(b);
        }
        printLine("[R6775_CELL] cell=" + mSpec.cell + " bounds=" + bs +
                  " w0Ms=" + std::to_string(ackStallW0Ms()) + " C=" + std::to_string(mSpec.conns) +
                  " relay=" + (mRelay ? "1" : "0"));

        std::vector<FileSpec> stage;
        for (const auto& r: mSpec.roles)
        {
            const auto size = sizeForRole(mBounds, r.sizeRole, r.want);
            ASSERT_TRUE(size) << invalidMessage(InvalidCode::Staging,
                                                "no size for role " + r.id + " in the bounds");
            RoleFile f;
            f.role = r;
            f.size = *size;
            f.cls = classOf(mBounds, static_cast<m_off_t>(f.size));
            mFiles.push_back(f);
            if (r.restored)
            {
                FileSpec sf;
                sf.size = f.size;
                sf.group = r.group;
                sf.pauseBeforeQuit = r.pauseBeforeQuit;
                sf.filledLater = r.pre > 0;
                stage.push_back(sf);
            }
        }
        mStage = std::make_unique<RestoreDriver>(mT, mSpec.cell, stage);
        ASSERT_NO_FATAL_FAILURE(mStage->prepare({}, mBounds));
        createFreshFiles();
        if (!stage.empty())
        {
            // Every group's pool is rotated, the last one included, so no restored URL is a class
            // pool's current URL when the fresh roles start.
            StageOptions stageOpt;
            stageOpt.rotateAfterLastGroup = true;
            stageOpt.boundSession1 = true;
            ASSERT_NO_FATAL_FAILURE(mStage->stage(stageOpt));
            ASSERT_NO_FATAL_FAILURE(mStage->pauseFlagged());
            ASSERT_NO_FATAL_FAILURE(mStage->recordQuitPoint());
            std::map<std::size_t, m_off_t> pre;
            std::size_t idx = 0;
            for (const auto& r: mSpec.roles)
            {
                if (!r.restored)
                {
                    continue;
                }
                if (r.pre > 0)
                {
                    pre[idx] = static_cast<m_off_t>(r.pre);
                }
                ++idx;
            }
            ASSERT_NO_FATAL_FAILURE(mStage->fill(pre, mSpec.fillBps));
            mapStaged();
            ASSERT_NO_FATAL_FAILURE(mStage->quitAndRelaunch(
                relayRelaunch(mRelay ? mRelay->proxyUrl() : std::string{},
                              mRelay ? tunnelCounter() : std::function<std::size_t()>{})));
            bool poolRateGates = false;
            for (const auto& s: mSpec.silences)
            {
                poolRateGates = poolRateGates || s.at == ArmAt::PoolRate;
            }
            mGateCapActive = poolRateGates && mSpec.gateCapBps > 0;
            ASSERT_NO_FATAL_FAILURE(
                mStage->apply(mSpec.conns, mGateCapActive ? mSpec.gateCapBps : mSpec.capBps));
            for (const auto& s: mSpec.silences)
            {
                if (s.at == ArmAt::BeforeRelease)
                {
                    arm(s);
                }
            }
            startArmingThread();
            if (mSpec.beforeRelease)
            {
                mSpec.beforeRelease();
            }
            {
                std::lock_guard<std::mutex> g(mArmMutex);
                mGateFrom = Clock::now();
            }
            mReleasedAt = mStage->release();
            mE1 = std::make_unique<E1History>(api(), mSpec.cell);
            mE1->start(
                [this](const E1Sample& smp)
                {
                    onSample(smp);
                });
            ASSERT_TRUE(mStage->waitValid());
            printStaticBudgets();
            std::lock_guard<std::mutex> g(mFilesMutex);
            for (auto& f: mFiles)
            {
                for (const auto& sf: mStage->files())
                {
                    if (f.role.restored && sf.name == f.name)
                    {
                        f.tag = sf.tag;
                        f.fileno = sf.fileno;
                    }
                }
            }
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(mStage->apply(mSpec.conns, mSpec.capBps));
            if (mRelay)
            {
                std::string why;
                ASSERT_TRUE(routeThroughRelay(api(), mRelay->proxyUrl(), tunnelCounter(), why))
                    << invalidMessage(InvalidCode::NotEngaged, why);
            }
            startArmingThread();
            mReleasedAt = Clock::now();
            mE1 = std::make_unique<E1History>(api(), mSpec.cell);
            mE1->start(
                [this](const E1Sample& smp)
                {
                    onSample(smp);
                });
        }
        ASSERT_NO_FATAL_FAILURE(startFresh());
    }

    // ---- accessors ----

    ::mega::MegaApi& api()
    {
        return *mT.megaApi[0];
    }

    const ScenarioSpec& spec() const
    {
        return mSpec;
    }

    // A copy of the role's record (the arming thread completes fresh roles' URLs).
    RoleFile file(const std::string& id) const
    {
        std::lock_guard<std::mutex> g(mFilesMutex);
        for (const auto& f: mFiles)
        {
            if (f.role.id == id)
            {
                return f;
            }
        }
        throw std::runtime_error("no role " + id);
    }

    std::vector<RoleFile> files() const
    {
        std::lock_guard<std::mutex> g(mFilesMutex);
        return mFiles;
    }

    StallEvents& events()
    {
        return mEvents;
    }

    E1History& e1()
    {
        return *mE1;
    }

    ScopedWsCellLogEcho& echo()
    {
        return *mEcho;
    }

    RestartOracle& ro()
    {
        return mRo;
    }

    TransferRecorder& recorder()
    {
        return mStage->finishes();
    }

    // The remote folder the restored roles upload to.
    ::mega::MegaHandle uploadFolder() const
    {
        return mStage ? mStage->folder() : ::mega::INVALID_HANDLE;
    }

    RelayTargeting* targeting()
    {
        return mTargeting.get();
    }

    Clock::time_point releasedAt() const
    {
        return mReleasedAt;
    }

    std::optional<Clock::time_point> armedAt(const std::string& id) const
    {
        std::lock_guard<std::mutex> g(mArmMutex);
        const auto it = mArmedAt.find(id);
        return it == mArmedAt.end() ? std::nullopt : std::optional<Clock::time_point>(it->second);
    }

    // The URL hash a role is bound to now (fresh files: their pool), else its hint.
    std::string currentUrlh(const std::string& id)
    {
        const auto& f = file(id);
        if (const auto last = mE1 ? mE1->last() : std::nullopt)
        {
            if (f.tag)
            {
                if (const auto* e = findFileByTag(last->s, f.tag); e && !e->urlh.empty())
                {
                    return e->urlh;
                }
            }
        }
        return f.urlh;
    }

    bool completed(const std::string& id)
    {
        return recorder().completedOk(file(id).name);
    }

    bool finished(const std::string& id)
    {
        return recorder().finish(file(id).name).has_value();
    }

    std::vector<Fire> firesOn(const std::string& id)
    {
        return mEvents.firesOf(file(id).urlh);
    }

    // Fires on pools of none of `ids`.
    std::vector<Fire> firesOutside(const std::vector<std::string>& ids)
    {
        std::set<std::string> hs;
        for (const auto& id: ids)
        {
            hs.insert(file(id).urlh);
        }
        std::vector<Fire> out;
        for (const auto& f: mEvents.fires())
        {
            if (!hs.count(f.urlh))
            {
                out.push_back(f);
            }
        }
        return out;
    }

    // First open of the role's URL after the release.
    std::optional<Clock::time_point> firstOpen(const std::string& id)
    {
        const auto o = mEvents.opensOf(file(id).urlh, mReleasedAt);
        return o.empty() ? std::nullopt : std::optional<Clock::time_point>(o.front().t);
    }

    // ---- control ----

    // Polls `pred` every 200 ms until true or `ms` elapsed.
    bool waitFor(const std::function<bool()>& pred, const long long ms)
    {
        const auto t0 = Clock::now();
        while (msSince(t0) < ms)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(Ms(200));
        }
        return pred();
    }

    // `ledger`: the runway ledger of a gated SendCap arm (runwayLedger), printed on the arm line.
    void arm(const SilenceSpec& s, const std::string& ledger = {})
    {
        const RoleFile f = file(s.target);
        const std::string url = f.url;
        const bool closeHeal = s.healOnFire && s.healAt == HealAt::Close &&
                               (s.kind == Silence::SendCap || s.kind == Silence::RecvSwallow);
        const bool seamHealOnFire = s.healOnFire && !closeHeal;
        switch (s.kind)
        {
            case Silence::SendCap:
                armUrlSeam(url,
                           ::mega::WsUrlSeamHook::Mode::SendCap,
                           s.param,
                           s.connLimit,
                           seamHealOnFire);
                if (s.swallowRecv)
                {
                    armUrlSeam(url,
                               ::mega::WsUrlSeamHook::Mode::RecvSwallow,
                               0,
                               s.connLimit,
                               seamHealOnFire);
                }
                break;
            case Silence::SendBlock:
                armUrlSeam(url, ::mega::WsUrlSeamHook::Mode::SendBlock, s.param, 0, seamHealOnFire);
                break;
            case Silence::RecvSwallow:
                armUrlSeam(url, ::mega::WsUrlSeamHook::Mode::RecvSwallow, 0, 0, seamHealOnFire);
                break;
            case Silence::Relay:
                if (mTargeting)
                {
                    mTargeting->addTarget(url, s.relay, s.healOnFire, s.relayAfterHeal);
                    std::vector<std::uint16_t> ports;
                    for (const auto& o: mEvents.opensOf(f.urlh))
                    {
                        if (!mEvents.closeOf(o.conn, o.t))
                        {
                            ports.push_back(o.port);
                        }
                    }
                    (void)mTargeting->armOpenPorts(url, ports);
                }
                break;
            case Silence::RelayHost:
                if (mRelay)
                {
                    mRelay->armHostAtConnect(urlHost(url), s.relay);
                }
                break;
        }
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            mArmedAt[s.target] = Clock::now();
            mArmedSpecs[s.target] = s;
            if (closeHeal)
            {
                mHealAtClose.insert(s.target);
            }
            else
            {
                mHealAtClose.erase(s.target);
            }
        }
        printLine("[R6775_ARM] cell=" + mSpec.cell + " target=" + s.target + " urlh=" + f.urlh +
                  " kind=" + std::to_string(static_cast<int>(s.kind)) + " param=" +
                  std::to_string(s.param) + " healOnFire=" + (s.healOnFire ? "1" : "0") +
                  " healAt=" + (!s.healOnFire ? "-" : (closeHeal ? "close" : "fire")) +
                  (s.swallowRecv ? " swallowRecv=1" : "") +
                  (ledger.empty() ? std::string{} : " " + ledger));
    }

    void heal(const std::string& id)
    {
        const RoleFile f = file(id);
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            mHealAtClose.erase(id);
        }
        healUrlSeam(f.url);
        if (mTargeting)
        {
            mTargeting->deactivate(f.url);
        }
    }

    // Seam engagement: the rule of the role's URL was hit at least once.
    bool seamEngaged(const std::string& id)
    {
        const auto st = urlSeamStats(file(id).url);
        return st.blockedSends > 0 || st.blockWaits > 0 || st.swallowed > 0;
    }

    // The pool-rate gate of the target was not met (ArmAt::PoolRate): it is never armed.
    bool gateFailed(const std::string& id) const
    {
        std::lock_guard<std::mutex> g(mValidityMutex);
        return mGateInvalid.count(id) > 0;
    }

    // STAGING (pool-rate gate not met, or a fire outside the registered rate sources) /
    // NOT_ENGAGED / HEALED_EARLY / SAME_POOL for a target; empty when valid.
    std::optional<std::pair<InvalidCode, std::string>> validity(const std::string& id)
    {
        {
            std::lock_guard<std::mutex> g(mValidityMutex);
            if (const auto it = mGateInvalid.find(id); it != mGateInvalid.end())
            {
                return std::make_pair(InvalidCode::Staging, it->second);
            }
        }
        if (auto v = engagementValidity(id))
        {
            return v;
        }
        return rateSourceValidity(id);
    }

    // NOT_ENGAGED / HEALED_EARLY / SAME_POOL for a target; empty when valid.
    std::optional<std::pair<InvalidCode, std::string>> engagementValidity(const std::string& id)
    {
        const RoleFile f = file(id);
        SilenceSpec s;
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            const auto it = mArmedSpecs.find(id);
            if (it == mArmedSpecs.end())
            {
                return std::make_pair(InvalidCode::NotEngaged, "target " + id + " never armed");
            }
            s = it->second;
        }
        {
            std::lock_guard<std::mutex> g(mValidityMutex);
            if (mSamePool.count(id))
            {
                return std::make_pair(InvalidCode::SamePool,
                                      "a class pool had the URL of " + id + " at arm time");
            }
        }
        if (s.kind == Silence::RelayHost)
        {
            std::string why;
            const auto v = mRelay ? mRelay->validity(&why) : ::sdk_test::RelayValidity::NotEngaged;
            if (v != ::sdk_test::RelayValidity::Valid)
            {
                return std::make_pair(InvalidCode::NotEngaged, "host arm of " + id + ": " + why);
            }
            return std::nullopt;
        }
        if (s.kind == Silence::Relay)
        {
            std::string why;
            const auto v = mRelay ? mRelay->validity(&why) : ::sdk_test::RelayValidity::NotEngaged;
            if (v == ::sdk_test::RelayValidity::HealedEarly)
            {
                return std::make_pair(InvalidCode::HealedEarly, why);
            }
            if (v == ::sdk_test::RelayValidity::NotEngaged || !mTargeting ||
                mTargeting->armedCount(f.url) == 0)
            {
                return std::make_pair(InvalidCode::NotEngaged,
                                      "relay arm of " + id + " did not engage: " + why);
            }
            return std::nullopt;
        }
        if (!seamEngaged(id))
        {
            return std::make_pair(InvalidCode::NotEngaged, "the seam of " + id + " was never hit");
        }
        std::lock_guard<std::mutex> g(mValidityMutex);
        const auto he = mHealedEarly.find(id);
        if (he != mHealedEarly.end())
        {
            return std::make_pair(InvalidCode::HealedEarly, he->second);
        }
        return std::nullopt;
    }

    // STAGING: a fire on the target whose window came from a rate source the cell did not register
    // (SilenceSpec::rateSrc), e.g. a cold rate where the cell built a known pool rate. Such a run
    // can neither pass nor fail on its window.
    // The rate sources registered for `id`'s silence (empty: any).
    std::set<std::string> registeredRateSrc(const std::string& id) const
    {
        for (const auto& s: mSpec.silences)
        {
            if (s.target == id)
            {
                return s.rateSrc;
            }
        }
        return {};
    }

    std::optional<std::pair<InvalidCode, std::string>> rateSourceValidity(const std::string& id)
    {
        std::set<std::string> registered;
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            const auto it = mArmedSpecs.find(id);
            if (it == mArmedSpecs.end())
            {
                return std::nullopt;
            }
            registered = it->second.rateSrc;
        }
        if (registered.empty())
        {
            return std::nullopt;
        }
        for (const auto& fire: mEvents.firesOf(file(id).urlh))
        {
            const auto l2 = findL2(*mEcho, fire, mReleasedAt);
            const std::string src = l2 ? lineField(l2->text, "rateSrc") : std::string{};
            if (!src.empty() && !registered.count(src))
            {
                std::string set;
                for (const auto& r: registered)
                {
                    set += (set.empty() ? "" : "|") + r;
                }
                return std::make_pair(
                    InvalidCode::Staging,
                    "a fire on " + id + " at rateSrc=" + src + " w=" + lineField(l2->text, "w") +
                        "ds Rp=" + lineField(l2->text, "Rp") + ", registered " + set);
            }
        }
        return std::nullopt;
    }

    // Records the restart oracle's "before" (the restored pick) and "after" (a re-pick on another
    // URL) of a role from the E1 history.
    std::optional<Clock::time_point> recordRestart(const std::string& id)
    {
        const RoleFile f = file(id);
        bool before = false;
        std::optional<Clock::time_point> afterAt;
        for (const auto& smp: mE1->samples())
        {
            const auto* e = findFileByTag(smp.s, f.tag);
            if (!e || !e->keySnapshotted)
            {
                continue;
            }
            if (!before && e->urlh == f.urlh)
            {
                mRo.recordBefore(*e);
                before = true;
            }
            else if (before && e->urlh != f.urlh && !afterAt)
            {
                mRo.recordAfter(*e);
                afterAt = smp.t;
            }
        }
        if (!before)
        {
            // Never seen at a pick in this session: the session-1 pick stands in.
            Snapshot::File fake;
            fake.tag = f.tag;
            fake.keySnapshotted = !f.keyFp1.empty();
            fake.keyFp = f.keyFp1;
            fake.urlh = f.urlh;
            fake.fileno = f.fileno;
            mRo.recordBefore(fake);
        }
        return afterAt;
    }

    // MO (+ RO for `restarted`) over every role; requireAll: every role must have completed.
    // Cancels the unfinished roles among `ids` (helpers whose purpose ended with the verdict:
    // credits flowing at a fire, not their completion; L6) and leaves them out of MO. Returns the
    // ids cancelled.
    std::vector<std::string> cancelUnfinished(const std::vector<std::string>& ids)
    {
        std::vector<std::string> out;
        std::unique_ptr<::mega::MegaTransferList> list{
            api().getTransfers(::mega::MegaTransfer::TYPE_UPLOAD)};
        for (const auto& id: ids)
        {
            if (finished(id))
            {
                continue;
            }
            const std::string name = file(id).name;
            for (int i = 0; list && i < list->size(); ++i)
            {
                auto* t = list->get(i);
                if (t && t->getFileName() && name == t->getFileName())
                {
                    api().cancelTransfer(t);
                    out.push_back(id);
                    std::lock_guard<std::mutex> g(mArmMutex);
                    mCancelled.insert(id);
                    break;
                }
            }
        }
        return out;
    }

    bool cancelled(const std::string& id) const
    {
        std::lock_guard<std::mutex> g(mArmMutex);
        return mCancelled.count(id) > 0;
    }

    MoResult verify(const std::set<std::string>& restarted = {},
                    const bool requireAll = true,
                    const std::map<std::string, Clock::time_point>& restartAt = {},
                    const bool requireDownload = true)
    {
        std::vector<MoFile> mo;
        for (const auto& f: files())
        {
            if (cancelled(f.role.id))
            {
                continue;
            }
            MoFile m;
            m.name = f.name;
            m.path = f.path;
            m.tag = f.tag ? f.tag : tagOfFinished(f.name);
            m.restarted = restarted.count(f.role.id) > 0;
            if (const auto it = restartAt.find(f.role.id); it != restartAt.end())
            {
                m.restartAt = it->second;
            }
            mo.push_back(m);
        }
        return verifyFiles(api(), mRo, recorder(), mo, mEcho.get(), requireAll, requireDownload);
    }

    bool report(const Outcome outcome, const std::string& detail)
    {
        return reportVerdict(mSpec.cell, mSpec.expect, outcome, detail);
    }

    ::sdk_test::ISilentRelay* relayIf()
    {
        return mRelay;
    }

    // Quit mid-cell (no logout) and relaunch on the same cache: every armed tunnel is dropped
    // first and never resumed, every seam healed. The relaunched session goes direct (or through
    // the relay when viaRelay), applies C, releases the restore and maps the roles' new tags.
    // Returns the quit duration (MegaApi destruction) in ms, -1 on a set-up failure.
    long long quitRelaunch(const bool viaRelay)
    {
        stopArmingThread();
        for (const auto& f: files())
        {
            if (!f.url.empty())
            {
                healUrlSeam(f.url);
            }
        }
        if (mTargeting)
        {
            mTargeting->dropAllArmed();
        }
        if (mE1)
        {
            mE1->stop();
        }
        std::unique_ptr<char[]> session(mT.dumpSession());
        if (!session)
        {
            ADD_FAILURE() << "dumpSession failed";
            return -1;
        }
        const auto q0 = Clock::now();
        mStage->hardQuit();
        const long long quitMs = msSince(q0);
        printLine("[R6775_QUIT] cell=" + mSpec.cell + " quitMs=" + std::to_string(quitMs));
        mStage->relaunch(session.get(),
                         relayRelaunch(viaRelay && mRelay ? mRelay->proxyUrl() : std::string{},
                                       std::function<std::size_t()>{}));
        if (::testing::Test::HasFatalFailure())
        {
            return -1;
        }
        mStage->apply(mSpec.conns, mSpec.capBps);
        mReleasedAt = mStage->release();
        mE1 = std::make_unique<E1History>(api(), mSpec.cell);
        mE1->start(
            [this](const E1Sample& smp)
            {
                onSample(smp);
            });
        // Map the roles to the restored transfers by name; the restart oracle's sides follow them
        // to their new tags.
        std::map<int, int> oldToNew;
        const auto t0 = Clock::now();
        while (msSince(t0) < 60000)
        {
            const auto snaps = snapshotsByName(api(), 10);
            std::size_t mapped = 0;
            std::lock_guard<std::mutex> g(mFilesMutex);
            for (auto& f: mFiles)
            {
                const auto it = snaps.find(f.name);
                if (it != snaps.end())
                {
                    if (f.tag && f.tag != it->second.tag)
                    {
                        oldToNew[f.tag] = it->second.tag;
                    }
                    f.tag = it->second.tag;
                    f.fileno = it->second.wsFileno;
                    ++mapped;
                }
                else if (recorder().finish(f.name))
                {
                    ++mapped;
                }
            }
            if (mapped == mFiles.size())
            {
                break;
            }
            std::this_thread::sleep_for(Ms(200));
        }
        mRo.rekeyTags(oldToNew);
        return quitMs;
    }

    // Called on the closing thread for every SDK-side close, inside WsConn::closeWS before the
    // connection is marked CLOSED (a cell may hold the worker there); empty: none.
    void setCloseHook(std::function<void(const ConnClose&)> fn)
    {
        std::lock_guard<std::mutex> g(mCloseHookMutex);
        mCloseHook = std::move(fn);
    }

    // Heals every seam and relay target, drops armed tunnels, cancels the uploads.
    void cleanup()
    {
        if (mCleaned)
        {
            return;
        }
        mCleaned = true;
        setCloseHook({});
        stopArmingThread();
        for (const auto& f: files())
        {
            if (!f.url.empty())
            {
                healUrlSeam(f.url);
            }
        }
        if (mTargeting)
        {
            mTargeting->dropAllArmed();
        }
        if (mE1)
        {
            mE1->stop();
            printLine("[R6775_E1] cell=" + mSpec.cell + " samples=" + std::to_string(mE1->count()) +
                      " timeouts=" + std::to_string(mE1->timeouts()) +
                      " lagMaxMs=" + std::to_string(mE1->lagMaxMs()) +
                      " buildMaxMs=" + std::to_string(mE1->buildMaxMs()));
        }
        if (mRelay)
        {
            // E1 credits on armed relay ports: in a hold with no byte forwarded since the arm
            // (creditsPreHold: residue or a stale stamp) or after forwarded bytes (creditsInHold).
            std::uint64_t preHold = 0;
            std::uint64_t inHold = 0;
            const auto tunnels = mRelay->tunnels();
            for (const auto& t: tunnels)
            {
                preHold += t.creditsPreHold;
                inHold += t.creditsInHold;
            }
            printLine("[R6775_RELAY] cell=" + mSpec.cell +
                      " tunnels=" + std::to_string(tunnels.size()) + " creditsPreHold=" +
                      std::to_string(preHold) + " creditsInHold=" + std::to_string(inHold));
        }
        mEvents.uninstall();
        if (mStage)
        {
            mStage->cleanup();
        }
        for (const auto& f: files())
        {
            if (!f.role.restored)
            {
                std::error_code ignore;
                fs::remove(f.path, ignore);
            }
        }
    }

    // Lines of the cell's log since the release.
    std::size_t lines(const char* marker, const std::string& alsoContains = {})
    {
        return countLines(*mEcho, marker, mReleasedAt, alsoContains);
    }

private:
    std::function<std::size_t()> tunnelCounter()
    {
        if (mLocalRelay)
        {
            return [r = mLocalRelay]()
            {
                return r->tunnelCount();
            };
        }
        return [r = mRelay]()
        {
            return r->tunnels().size();
        };
    }

    StallEvents::Callbacks callbacks()
    {
        StallEvents::Callbacks cb;
        cb.onOpen = [this](const ConnOpen& o)
        {
            if (mTargeting)
            {
                mTargeting->onOpen(o);
            }
        };
        cb.onClose = [this](const ConnClose& c)
        {
            if (mTargeting)
            {
                mTargeting->onClose(c);
            }
            if (c.reason == "ackstall")
            {
                healAtClose(c);
            }
            std::function<void(const ConnClose&)> fn;
            {
                std::lock_guard<std::mutex> g(mCloseHookMutex);
                fn = mCloseHook;
            }
            if (fn)
            {
                fn(c);
            }
        };
        cb.onFire = [this](const Fire& f)
        {
            ::mega::globalMegaTestHooks.wsUrlSeamHook.noteAckStallFire(f.conn);
            if (mTargeting)
            {
                mTargeting->onFire(f);
            }
        };
        cb.onInvalidated = [this](const std::string& urlh)
        {
            if (mTargeting)
            {
                mTargeting->onInvalidated(urlh);
            }
        };
        return cb;
    }

    // HealAt::Close: an ack-stall close of a connection of a target armed to heal at its close
    // heals the target's URL seam (once per arm), synchronously on the closing thread (the seam
    // takes only its own mutex, as noteAckStallFire from the fire observer).
    void healAtClose(const ConnClose& c)
    {
        std::set<std::string> pending;
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            pending = mHealAtClose;
        }
        for (const auto& id: pending)
        {
            const RoleFile f = file(id);
            if (f.urlh != c.urlh)
            {
                continue;
            }
            {
                std::lock_guard<std::mutex> g(mArmMutex);
                if (!mHealAtClose.erase(id))
                {
                    continue;
                }
            }
            healUrlSeam(f.url);
            long long afterFireMs = -1;
            const auto fires = mEvents.fires();
            for (auto it = fires.rbegin(); it != fires.rend(); ++it)
            {
                if (it->conn == c.conn && it->t <= c.t)
                {
                    afterFireMs = msBetween(it->t, c.t);
                    break;
                }
            }
            printLine("[R6775_HEAL] cell=" + mSpec.cell + " target=" + id + " urlh=" + c.urlh +
                      " at=close port=" + std::to_string(c.port) +
                      " afterFireMs=" + std::to_string(afterFireMs));
        }
    }

    void createFreshFiles()
    {
        for (auto& f: mFiles)
        {
            if (f.role.restored)
            {
                continue;
            }
            f.name = "r6775_" + mSpec.cell + "_" +
                     std::to_string(Clock::now().time_since_epoch().count()) + "_" + f.role.id +
                     ".bin";
            f.path = fs::absolute(u8path_compat(f.name));
            sdk_test::createRandomFile(f.path, f.size);
        }
    }

    // The static runway budget of each gated SendCap target once restored, from its PRE (the
    // restored progress, RestoreDriver::waitValid): what its gate and its silence may spend
    // (budgetB = size - PRE - needB; needB as runwayLedger). Printed for the margin report.
    void printStaticBudgets()
    {
        for (const auto& s: mSpec.silences)
        {
            if (s.at != ArmAt::PoolRate || s.kind != Silence::SendCap)
            {
                continue;
            }
            const RoleFile f = file(s.target);
            long long pre = -1;
            for (const auto& sf: mStage->files())
            {
                pre = sf.name == f.name ? static_cast<long long>(sf.preRestored) : pre;
            }
            const long long conns = std::max(mSpec.conns, 1);
            const long long needB =
                s.param == 0 ? 1 : conns * (static_cast<long long>(s.param) + 2 * kWsFrameMaxBytes);
            printLine("[R6775_BUDGET] cell=" + mSpec.cell + " target=" + s.target +
                      " sizeB=" + std::to_string(f.size) + " preB=" + std::to_string(pre) +
                      " needB=" + std::to_string(needB) +
                      " budgetB=" + std::to_string(static_cast<long long>(f.size) - pre - needB));
        }
    }

    void mapStaged()
    {
        std::size_t i = 0;
        for (auto& f: mFiles)
        {
            if (!f.role.restored)
            {
                continue;
            }
            const auto& sf = mStage->files()[i++];
            f.name = sf.name;
            f.path = sf.path;
            f.url = sf.url;
            f.urlh = sf.urlh;
            f.keyFp1 = sf.keyFp1;
        }
    }

    void startFresh()
    {
        std::unique_ptr<::mega::MegaNode> folder{api().getNodeByHandle(mStage->folder())};
        ASSERT_TRUE(folder) << "no cell folder";
        auto options = makeDefaultUploadOptions();
        for (auto& f: mFiles)
        {
            if (f.role.restored)
            {
                continue;
            }
            api().startUpload(path_u8string(f.path), folder.get(), nullptr, &options, nullptr);
            for (const auto& s: mSpec.silences)
            {
                if (s.target == f.role.id && s.at == ArmAt::BeforeRelease)
                {
                    std::lock_guard<std::mutex> g(mArmMutex);
                    mPendingBound.push_back(s);
                }
            }
        }
    }

    int tagOfFinished(const std::string& name)
    {
        const auto fin = recorder().finish(name);
        return fin ? fin->tag : 0;
    }

    // The arming thread: FirstCredit (restored and fresh) and Bound/fresh BeforeRelease arms.
    void startArmingThread()
    {
        std::vector<SilenceSpec> pending;
        for (const auto& s: mSpec.silences)
        {
            if (s.at == ArmAt::FirstCredit || s.at == ArmAt::Bound || s.at == ArmAt::PoolRate)
            {
                pending.push_back(s);
            }
        }
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            for (const auto& s: pending)
            {
                mPendingBound.push_back(s);
            }
        }
        mArmStop = false;
        mArmThread = std::thread(
            [this]()
            {
                armingLoop();
            });
    }

    void stopArmingThread()
    {
        mArmStop = true;
        if (mArmThread.joinable())
        {
            mArmThread.join();
        }
    }

    // A pool-rate gate not met within kPoolRateGateTimeoutMs of the release, or whose target
    // finished first: recorded for validity() (INVALID_STAGING); true when it is over.
    bool gateExpired(const std::string& id,
                     const RoleFile& f,
                     const Clock::time_point from,
                     const std::string& state)
    {
        const bool finished = mStage && mStage->finishes().finish(f.name).has_value();
        if (!finished && msSince(from) <= kPoolRateGateTimeoutMs)
        {
            return false;
        }
        const std::string why = "the pool rate of " + id + " was not known " +
                                (finished ? std::string("before it finished") :
                                            std::to_string(kPoolRateGateTimeoutMs / 1000) +
                                                " s after the release (or its admission)") +
                                " (" + (state.empty() ? std::string("no credit") : state) + ")";
        {
            std::lock_guard<std::mutex> g(mValidityMutex);
            mGateInvalid[id] = why;
        }
        printLine("[R6775_GATE] cell=" + mSpec.cell + " target=" + id + " not met: " + why);
        return true;
    }

    // The pool-rate gate of a restored target counts from its admission: a target that waits in
    // its class (L1 wait, no admit yet) is not expired; one with no L1 line counts from `from`.
    std::optional<Clock::time_point> gateExpiryFrom(const RoleFile& f, const Clock::time_point from)
    {
        if (!f.role.restored)
        {
            return from;
        }
        if (const auto adm = admitLineAt(*mEcho, f.urlh, from))
        {
            return std::max(from, *adm);
        }
        if (!mEcho->lines("[WsAdmit] wait urlh=" + f.urlh + " ", from).empty())
        {
            return std::nullopt;
        }
        return from;
    }

    // SilenceSpec::allConnsOpen: the OPEN connections of the target's pool.
    static unsigned connsOpen(const Snapshot& s, const RoleFile& f)
    {
        unsigned n = 0;
        if (const auto* p = poolOfUrlh(s, f.urlh, f.role.restored))
        {
            for (const auto& c: p->conns)
            {
                n += c.readyState == 1 ? 1u : 0u;
            }
        }
        return n;
    }

    // The bounded wait of an allConnsOpen arm: over (INVALID_STAGING recorded) once the target
    // finished, kAllOpenWaitMs passed since its arm condition held, or its runway (leftB < 0: not
    // known) no longer covers what C connections stage in the hold.
    bool openWaitExpired(const std::string& id,
                         const RoleFile& f,
                         const Clock::time_point from,
                         const std::string& state,
                         const long long leftB)
    {
        const bool finished = mStage && mStage->finishes().finish(f.name).has_value();
        const long long needB = static_cast<long long>(mSpec.conns) * kHoldFillPerConnB;
        const bool noRunway = leftB >= 0 && leftB < needB;
        if (!finished && !noRunway && msSince(from) <= kAllOpenWaitMs)
        {
            return false;
        }
        const std::string why =
            state + " connections of " + id + " were open " +
            (finished ? std::string("before it finished") :
             noRunway ? "with leftB=" + std::to_string(leftB) + " < " + std::to_string(needB) :
                        std::to_string(kAllOpenWaitMs / 1000) + " s after its arm condition") +
            " (C=" + std::to_string(mSpec.conns) + "): a connection that is not open cannot stall";
        {
            std::lock_guard<std::mutex> g(mValidityMutex);
            mGateInvalid[id] = why;
        }
        printLine("[R6775_GATE] cell=" + mSpec.cell + " target=" + id + " not met: " + why);
        return true;
    }

    void armingLoop()
    {
        std::map<std::string, m_off_t> baseline;
        std::map<std::string, std::string> gateState; // the latest pool-rate gate values per target
        std::set<std::string> gateMet; // pool-rate gates met (an allConnsOpen arm may wait on)
        std::map<std::string, Clock::time_point> gateMetAt;
        std::map<std::string, Clock::time_point> openWaitFrom; // allConnsOpen waits
        std::map<std::string, std::string> openState; // their latest "k/C"
        while (!mArmStop)
        {
            std::vector<SilenceSpec> pending;
            std::optional<Clock::time_point> gateFrom;
            {
                std::lock_guard<std::mutex> g(mArmMutex);
                pending = mPendingBound;
                gateFrom = mGateFrom;
            }
            if (mT.megaApi.empty() || !mT.megaApi[0])
            {
                std::this_thread::sleep_for(Ms(25));
                continue;
            }
            // The gate cap ends once no pool-rate gate is pending (each is armed or failed). A gate
            // that is met and waits for its connections to open keeps it: the wait must not burn
            // the target's runway.
            if (mGateCapActive && std::none_of(pending.begin(),
                                               pending.end(),
                                               [](const SilenceSpec& x)
                                               {
                                                   return x.at == ArmAt::PoolRate;
                                               }))
            {
                mGateCapActive = false;
                api().setMaxUploadSpeed(mSpec.capBps);
                printLine("[R6775_GATE] cell=" + mSpec.cell +
                          " cap lifted capBps=" + std::to_string(mSpec.capBps));
            }
            if (pending.empty())
            {
                std::this_thread::sleep_for(Ms(25));
                continue;
            }
            Snapshot s;
            if (!fetchRestoreSnapshot(api(), s, 5) || !s.found)
            {
                std::this_thread::sleep_for(Ms(25));
                continue;
            }
            std::vector<std::string> done;
            for (const auto& p: pending)
            {
                RoleFile f = file(p.target);
                if (p.at == ArmAt::PoolRate && gateFrom && !gateMet.count(p.target))
                {
                    const auto from = gateExpiryFrom(f, *gateFrom);
                    if (from && gateExpired(p.target, f, *from, gateState[p.target]))
                    {
                        done.push_back(p.target);
                        continue;
                    }
                }
                if (const auto w = openWaitFrom.find(p.target);
                    w != openWaitFrom.end() &&
                    openWaitExpired(p.target, f, w->second, openState[p.target], -1))
                {
                    done.push_back(p.target);
                    continue;
                }
                const Snapshot::File* e = nullptr;
                for (const auto& x: s.files)
                {
                    const bool match =
                        f.role.restored ?
                            (x.urlh == f.urlh && x.size == static_cast<m_off_t>(f.size)) :
                            (x.size == static_cast<m_off_t>(f.size) && !x.hinted);
                    if (match)
                    {
                        e = &x;
                        break;
                    }
                }
                if (!e)
                {
                    continue;
                }
                if (!f.role.restored && e->bound && f.url.empty())
                {
                    for (const auto& pl: s.pools)
                    {
                        if (pl.urlh == e->urlh)
                        {
                            std::lock_guard<std::mutex> g(mFilesMutex);
                            for (auto& m: mFiles)
                            {
                                if (m.role.id == p.target)
                                {
                                    m.url = pl.url;
                                    m.urlh = pl.urlh;
                                    m.tag = e->tag;
                                    m.fileno = e->fileno;
                                    f = m;
                                }
                            }
                            break;
                        }
                    }
                }
                if (f.url.empty())
                {
                    continue;
                }
                bool fire = false;
                if (p.at == ArmAt::FirstCredit)
                {
                    const auto it = baseline.find(p.target);
                    if (it == baseline.end())
                    {
                        baseline[p.target] = e->confirmed;
                    }
                    else
                    {
                        fire = e->confirmed > it->second;
                    }
                }
                else if (p.at == ArmAt::PoolRate)
                {
                    fire = gateMet.count(p.target) > 0 ||
                           (gateFrom && poolRateKnown(mEvents,
                                                      s,
                                                      f.urlh,
                                                      e->fileno,
                                                      *gateFrom,
                                                      gateState[p.target]));
                    if (fire && gateMet.insert(p.target).second)
                    {
                        gateMetAt[p.target] = Clock::now();
                        printLine("[R6775_GATE] cell=" + mSpec.cell + " target=" + p.target +
                                  " met sinceReleaseMs=" + std::to_string(msSince(*gateFrom)) +
                                  " " + gateState[p.target]);
                    }
                }
                else
                {
                    fire = e->bound;
                }
                if (fire && p.allConnsOpen)
                {
                    const unsigned n = connsOpen(s, f);
                    openState[p.target] = std::to_string(n) + "/" + std::to_string(mSpec.conns);
                    const auto* pool = poolOfUrlh(s, f.urlh, f.role.restored);
                    const long long leftB = static_cast<long long>(f.size) -
                                            static_cast<long long>(e->confirmed) -
                                            static_cast<long long>(pool ? pool->boutBytes : 0);
                    if (n < static_cast<unsigned>(mSpec.conns))
                    {
                        if (openWaitFrom.emplace(p.target, Clock::now()).second)
                        {
                            printLine("[R6775_GATE] cell=" + mSpec.cell + " target=" + p.target +
                                      " waits for C open connections (" + openState[p.target] +
                                      ") leftB=" + std::to_string(leftB));
                        }
                        if (openWaitExpired(p.target,
                                            f,
                                            openWaitFrom[p.target],
                                            openState[p.target],
                                            leftB))
                        {
                            done.push_back(p.target);
                        }
                        continue;
                    }
                    const auto w = openWaitFrom.find(p.target);
                    printLine("[R6775_GATE] cell=" + mSpec.cell + " target=" + p.target +
                              " all connections open (" + openState[p.target] + ") waitedMs=" +
                              std::to_string(w == openWaitFrom.end() ? 0 : msSince(w->second)) +
                              " leftB=" + std::to_string(leftB));
                }
                if (fire)
                {
                    if (f.role.restored && classPoolHasUrl(s, f.urlh))
                    {
                        std::lock_guard<std::mutex> g(mValidityMutex);
                        mSamePool.insert(p.target);
                    }
                    std::string ledger;
                    if (p.at == ArmAt::PoolRate && p.kind == Silence::SendCap)
                    {
                        const auto it = gateMetAt.find(p.target);
                        const RunwayLedger r =
                            runwayLedger(s,
                                         f,
                                         *e,
                                         p.param,
                                         static_cast<unsigned>(std::max(mSpec.conns, 1)),
                                         it == gateMetAt.end() ? -1 : msSince(it->second));
                        ledger = r.text();
                    }
                    arm(p, ledger);
                    done.push_back(p.target);
                }
            }
            if (!done.empty())
            {
                std::lock_guard<std::mutex> g(mArmMutex);
                mPendingBound.erase(std::remove_if(mPendingBound.begin(),
                                                   mPendingBound.end(),
                                                   [&done](const SilenceSpec& x)
                                                   {
                                                       return std::find(done.begin(),
                                                                        done.end(),
                                                                        x.target) != done.end();
                                                   }),
                                    mPendingBound.end());
            }
            std::this_thread::sleep_for(Ms(25));
        }
    }

    // E1 sampler thread: SAME_POOL at arm time, HEALED_EARLY for seams (a target connection
    // opened after the seam engaged and before the first fire, within the detection bound, that
    // is a reopen or beyond the C-connection ramp: healOpens) and relay credits on armed ports.
    void onSample(const E1Sample& smp)
    {
        std::map<std::string, SilenceSpec> armed;
        std::map<std::string, Clock::time_point> armedAt;
        {
            std::lock_guard<std::mutex> g(mArmMutex);
            armed = mArmedSpecs;
            armedAt = mArmedAt;
        }
        std::lock_guard<std::mutex> vg(mValidityMutex);
        for (const auto& [id, s]: armed)
        {
            const RoleFile f = file(id);
            if (f.role.restored && !mSameChecked.count(id))
            {
                mSameChecked.insert(id);
                if (classPoolHasUrl(smp.s, f.urlh))
                {
                    mSamePool.insert(id);
                }
            }
            if (s.kind == Silence::RelayHost)
            {
                continue;
            }
            if (s.kind == Silence::Relay)
            {
                // For HoldBoth/HoldDown the relay alone decides HEALED_EARLY (its pump flags any
                // byte sent to the client in the hold); a credit noted here only counts as
                // creditsPreHold unless bytes were forwarded since the arm.
                if (!mTargeting || (s.relay.mode != ::sdk_test::RelayMode::HoldBoth &&
                                    s.relay.mode != ::sdk_test::RelayMode::HoldDown))
                {
                    continue;
                }
                const auto ports = mTargeting->armedLivePorts();
                for (const auto& p: smp.s.pools)
                {
                    if (p.urlh != f.urlh)
                    {
                        continue;
                    }
                    for (const auto& c: p.conns)
                    {
                        const auto in = stampLower(smp, c.lastInboundAgeDs);
                        const auto inMax = stampUpper(smp, c.lastInboundAgeDs);
                        const auto armT = armedAt[id];
                        if (ports.count(c.localPort) && in && *in > armT + std::chrono::seconds(1))
                        {
                            // Provably after the hold settled: is it this port's open seed (the
                            // interval overlaps the open event within 300 ms)?
                            bool seed = false;
                            for (const auto& o: mEvents.opensOf(f.urlh))
                            {
                                seed = seed || (o.port == c.localPort && *in <= o.t + Ms(300) &&
                                                *inMax >= o.t - Ms(300));
                            }
                            if (!seed)
                            {
                                mTargeting->noteCredit(c.localPort);
                            }
                        }
                    }
                }
                continue;
            }
            if (!mEngagedAt.count(id))
            {
                const auto st = urlSeamStats(f.url);
                if (st.blockedSends > 0 || st.blockWaits > 0 || st.swallowed > 0)
                {
                    // The statistics are read live on this thread: the engagement is at or before
                    // now, whatever the sample's own time.
                    mEngagedAt[id] = Clock::now();
                }
                continue;
            }
            if (mHealedEarly.count(id))
            {
                continue;
            }
            const auto fires = mEvents.firesOf(f.urlh);
            const auto engaged = mEngagedAt[id];
            const auto limit = engaged + Ms(ackStallW0Ms() + 3000);
            const auto until = (fires.empty() || limit < fires.front().t) ? limit : fires.front().t;
            const auto late = healOpens(mEvents.opensOf(f.urlh),
                                        mReleasedAt,
                                        engaged,
                                        until,
                                        static_cast<std::size_t>(std::max(mSpec.conns, 1)));
            if (!late.empty())
            {
                mHealedEarly[id] = "a connection of " + id + " opened " +
                                   std::to_string(msBetween(engaged, late.front().t)) +
                                   "ms after the seam engaged, before the first fire (a reopen "
                                   "or beyond the C=" +
                                   std::to_string(mSpec.conns) + " ramp)";
            }
        }
    }

    ::SdkTest& mT;
    ScenarioSpec mSpec;
    ::sdk_test::SilentRelay* mLocalRelay = nullptr;
    ::sdk_test::ISilentRelay* mRelay = nullptr;
    RestartOracle mRo;
    // Helper roles cancelled after the verdict (cancelUnfinished; guarded by mArmMutex).
    std::set<std::string> mCancelled;
    std::unique_ptr<ScopedWsCellLogEcho> mEcho;
    std::unique_ptr<RelayTargeting> mTargeting;
    StallEvents mEvents;
    std::vector<m_off_t> mBounds;
    std::vector<RoleFile> mFiles;
    std::unique_ptr<RestoreDriver> mStage;
    std::unique_ptr<E1History> mE1;
    Clock::time_point mReleasedAt{};
    mutable std::mutex mArmMutex;
    std::map<std::string, Clock::time_point> mArmedAt;
    std::map<std::string, SilenceSpec> mArmedSpecs;
    std::set<std::string> mHealAtClose; // armed HealAt::Close targets not healed yet
    std::vector<SilenceSpec> mPendingBound;
    std::optional<Clock::time_point> mGateFrom; // pool-rate gates count credits from here
    std::atomic<bool> mGateCapActive{false};
    std::atomic<bool> mArmStop{false};
    std::thread mArmThread;
    mutable std::mutex mFilesMutex; // mFiles
    // Validity state (sampler and arming threads; read by the cell).
    mutable std::mutex mValidityMutex;
    std::set<std::string> mSameChecked;
    std::set<std::string> mSamePool;
    std::map<std::string, Clock::time_point> mEngagedAt;
    std::map<std::string, std::string> mHealedEarly;
    std::map<std::string, std::string> mGateInvalid; // pool-rate gates not met, with the reason
    std::mutex mCloseHookMutex;
    std::function<void(const ConnClose&)> mCloseHook;
    bool mCleaned = false;
};

// ---------------------------------------------------------------------------------------------
// Quiet anchors: a target's stall clock restarts at its last server frame or accepted write
// ---------------------------------------------------------------------------------------------

// The newest stamp of the OPEN connections of `id`'s URL in the latest E1 sample, at least `from`:
// its last server frame or accepted write. The product's stall clock runs from there (t_s is the
// last server frame), so a frame on a silent target (a distress event, any other
// frame) restarts it; every "never" window counts from here and is re-evaluated while it waits.
inline Clock::time_point quietSince(StallScenario& sc,
                                    const std::string& id,
                                    const Clock::time_point from)
{
    Clock::time_point t = from;
    const auto last = sc.e1().last();
    if (!last)
    {
        return t;
    }
    const std::string urlh = sc.currentUrlh(id);
    for (const auto& p: last->s.pools)
    {
        if (p.urlh != urlh)
        {
            continue;
        }
        for (const auto& c: p.conns)
        {
            if (c.readyState != 1)
            {
                continue;
            }
            for (const ::mega::dstime age: {c.lastInboundAgeDs, c.lastSendAgeDs})
            {
                if (const auto st = stampOf(last->t, age); st && *st > t)
                {
                    t = *st;
                }
            }
        }
    }
    return t;
}

// Server frames on `id`'s connections since `from`, from E1: an inbound stamp after `from` that
// moved by > 300 ms (the E1 ds jitter; a burst counts once), and the server distress events
// (event 5) on them, of all connections: "serverFrames(id)=n[+s,...] distress=n/all" (the first
// offsets, in s after `from`).
inline std::string serverFramesText(StallScenario& sc,
                                    const std::string& id,
                                    const Clock::time_point from)
{
    const std::string urlh = sc.currentUrlh(id);
    std::map<std::uint16_t, Clock::time_point> newest;
    std::vector<long long> offsetsS;
    for (const auto& smp: sc.e1().samples())
    {
        if (smp.t < from)
        {
            continue;
        }
        for (const auto& p: smp.s.pools)
        {
            if (p.urlh != urlh)
            {
                continue;
            }
            for (const auto& c: p.conns)
            {
                const auto in = stampOf(smp.t, c.lastInboundAgeDs);
                if (c.readyState != 1 || !c.localPort || !in)
                {
                    continue;
                }
                const auto it = newest.find(c.localPort);
                const auto prev = it == newest.end() ? from : it->second;
                if (*in > prev + Ms(300))
                {
                    offsetsS.push_back(msBetween(from, *in) / 1000);
                }
                newest[c.localPort] = std::max(prev, *in);
            }
        }
    }
    std::string list;
    for (std::size_t i = 0; i < offsetsS.size() && i < 5; ++i)
    {
        list += (list.empty() ? "+" : ",+") + std::to_string(offsetsS[i]);
    }
    // A distress line names its connection ("[this = <conn>]"): the URL of that connection's
    // newest open before the line.
    const auto opens = sc.events().opens();
    const auto distressLines = sc.echo().lines(kDistressMarker, from);
    std::size_t distress = 0;
    for (const auto& l: distressLines)
    {
        const ConnOpen* owner = nullptr;
        for (const auto& o: opens)
        {
            if (o.t <= l.when && (!owner || o.t > owner->t) && lineHasConn(l.text, ptrText(o.conn)))
            {
                owner = &o;
            }
        }
        distress += owner && owner->urlh == urlh ? 1u : 0u;
    }
    return "serverFrames(" + id + ")=" + std::to_string(offsetsS.size()) + "[" + list +
           "] distress=" + std::to_string(distress) + "/" + std::to_string(distressLines.size());
}

// True once `id` has been quiet (quietSince(from)) for longer than quietMs.
inline bool quietFor(StallScenario& sc,
                     const std::string& id,
                     const Clock::time_point from,
                     const long long quietMs)
{
    return msSince(quietSince(sc, id, from)) > quietMs;
}

// The anchor each target's quiet time counts from (quietSince).
using AnchorFn = std::function<Clock::time_point(const std::string&)>;

// How far `id`'s quiet anchor moved past `from` (quietSince): a frame or a write restarted its
// stall clock.
inline long long quietShiftMs(StallScenario& sc,
                              const std::string& id,
                              const Clock::time_point from)
{
    return msBetween(from, quietSince(sc, id, from));
}

// Polls `done` for capMs, extended by as much as the stall clock of any of `ids` was restarted:
// per episode (from `from`, then from each fire after it), how far its quiet anchor moved past
// the episode's start (a frame or a write restarted the clock, so its next fire is due later).
// The extension is capMs at most (a target whose stamps keep moving is not silent).
// capMs is re-evaluated at each poll (a cap that follows the window the build publishes).
inline bool waitQuietShifted(StallScenario& sc,
                             const std::vector<std::string>& ids,
                             const AnchorFn& from,
                             const std::function<bool()>& done,
                             const std::function<long long()>& capMs)
{
    const auto t0 = Clock::now();
    std::map<std::string, std::map<Clock::time_point, long long>> shiftMs;
    for (;;)
    {
        if (done())
        {
            return true;
        }
        long long extraMs = 0;
        for (const auto& id: ids)
        {
            const auto start = from(id);
            auto episode = start;
            for (const auto& f: sc.firesOn(id))
            {
                episode = f.t > episode ? f.t : episode;
            }
            auto& shifts = shiftMs[id];
            shifts[episode] = quietShiftMs(sc, id, episode);
            long long sum = 0;
            for (const auto& [at, ms]: shifts)
            {
                sum += at >= start ? ms : 0;
            }
            extraMs = std::max(extraMs, sum);
        }
        const long long cap = capMs();
        if (msSince(t0) >= cap + std::min(extraMs, cap))
        {
            return done();
        }
        std::this_thread::sleep_for(Ms(200));
    }
}

inline bool waitQuietShifted(StallScenario& sc,
                             const std::vector<std::string>& ids,
                             const AnchorFn& from,
                             const std::function<bool()>& done,
                             const long long capMs)
{
    return waitQuietShifted(sc,
                            ids,
                            from,
                            done,
                            [capMs]()
                            {
                                return capMs;
                            });
}

} // namespace mega::test::wsupload::restore::cellsb

#endif // MEGA_USE_WSUPLOAD && !NDEBUG

#ifndef WS_CELLSB_REQUIRE_EXTENDED
// Hooks-off (or no WS upload): every cell has skipped at WS_RESTORE_REQUIRE_HOOKS() already; this
// keeps the call sites outside their #ifndef NDEBUG blocks compiling.
#define WS_CELLSB_REQUIRE_EXTENDED() \
    do \
    {} \
    while (0)
#endif
