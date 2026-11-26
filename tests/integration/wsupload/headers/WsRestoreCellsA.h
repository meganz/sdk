/**
 * @file WsRestoreCellsA.h
 * @brief SDK-6775 helpers of the restore / growth / admission cells in SdkWsUploadRestore_test.cpp.
 *
 *  - Registered expectations per arm (R6775_ARM = a0 | a0r | a1 | a2m | a2, default a2: the
 *    candidate MR CI runs) and the verdict line. A cell computes the same criteria on every arm;
 *    only the expected outcome is looked up.
 *  - Completion-frame clock, D6Tracker (open connections of completed pinned pools),
 *    handshake / invalidation / ack-stall counters.
 *  - MO over the restored files of a RestoreDriver (the staging itself, the environment and arm
 *    helpers and the transfer recorder are in WsRestoreStaging.h).
 *
 * Debug (test hooks) builds with MEGA_USE_WSUPLOAD only.
 */

#pragma once

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)

#include "../stdfs.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "mega/transfer/ws/ws_pool_mgr.h"
#include "mega/transfer/ws/wsupload_internal.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/WsRestoreHarness.h"
#include "wsupload/headers/WsRestoreStaging.h"
#include "wsupload/headers/WsUploadTestHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// Extended-local cells need R6775_EXTENDED=1.
#define WS_RESTORE_REQUIRE_EXTENDED() \
    if (!::mega::test::wsupload::restore::extendedAllowed()) \
    GTEST_SKIP() << "extended-local: set R6775_EXTENDED=1"

namespace mega::test::wsupload::restore::cellsa
{

// ---------------------------------------------------------------------------------------------
// Environment, arms, verdicts
// ---------------------------------------------------------------------------------------------

// Registered outcome per arm: 'R' RED_AS_REGISTERED, 'G' PASS, 'T' tracking (PASS plus
// TRACKING_RED when the strict bound is broken), '-' not registered (RECORDED, no verdict).
struct Expectation
{
    char a0 = '-';
    char a1 = '-';
    char a2m = '-';
    char a2 = '-';
    char a2noB1 = '-'; // r67d: a2 without the kick's wake of the admission pass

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
            case Arm::A2noS3:
            case Arm::A2noR64:
            case Arm::A2noR65:
            case Arm::A2noFB05:
            case Arm::A2Turn0:
            case Arm::A2noRev64:
            case Arm::A2noRC6:
            case Arm::A2noStuck:
            case Arm::A2noRAF:
                return '-';
            case Arm::A2noB1:
                return a2noB1;
        }
        return '-';
    }
};

// Prints the verdict line. True when the outcome is the registered one (PASS,
// RED_AS_REGISTERED, tracking) or nothing is registered for the arm (RECORDED).
inline bool reportVerdict(const std::string& cell,
                          const Expectation& e,
                          const bool observedRed,
                          const std::string& detail)
{
    const Arm arm = declaredArm();
    const char x = e.at(arm);
    const std::string d = std::string("arm=") + armName(arm) +
                          " observedRed=" + (observedRed ? "1" : "0") + " " + detail;
    if (x == '-')
    {
        printLine("[R6775_VERDICT] cell=" + cell + " verdict=RECORDED " + d);
        return true;
    }
    if (x == 'T')
    {
        logVerdict(cell, VerdictClass::Pass, d + (observedRed ? " TRACKING_RED" : ""));
        if (observedRed)
        {
            printLine("TRACKING_RED cell=" + cell + " " + d);
        }
        return true;
    }
    const VerdictClass v = classifyVerdict(x == 'R', observedRed);
    logVerdict(cell, v, d);
    return v == VerdictClass::Pass || v == VerdictClass::RedAsRegistered;
}

// ---------------------------------------------------------------------------------------------
// E1 helpers
// ---------------------------------------------------------------------------------------------

// OPEN connections over every pool (retiring included) with this urlh; pinned only if asked.
inline unsigned openConnsOfUrlh(const Snapshot& s, const std::string& urlh, const bool pinnedOnly)
{
    unsigned open = 0;
    for (const auto& p: s.pools)
    {
        if (p.urlh == urlh && (!pinnedOnly || p.pinned))
        {
            open += p.openConns;
        }
    }
    return open;
}

inline const Snapshot::Pool* pinnedPoolOfUrlh(const Snapshot& s, const std::string& urlh)
{
    const Snapshot::Pool* retiring = nullptr;
    for (const auto& p: s.pools)
    {
        if (p.pinned && p.urlh == urlh)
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

// ---------------------------------------------------------------------------------------------
// Hook scopes (each clears its hook on destruction; the lambdas own their state)
// ---------------------------------------------------------------------------------------------

// Completion frames per fileno (onWsUploadDropCompletion, observe only: never drops).
class CompletionFrameClock
{
public:
    CompletionFrameClock():
        mState(std::make_shared<State>())
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadDropCompletion =
            [state = mState](std::uint32_t fileno)
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            state->frames.emplace(fileno, Clock::now());
            return false;
        };
    }

    ~CompletionFrameClock()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
    }

    CompletionFrameClock(const CompletionFrameClock&) = delete;
    CompletionFrameClock& operator=(const CompletionFrameClock&) = delete;

    std::map<std::uint32_t, Clock::time_point> frames() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return mState->frames;
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        std::map<std::uint32_t, Clock::time_point> frames;
    };

    std::shared_ptr<State> mState;
};

// WS handshakes per pool URL (onWsHandshake, observe only).
class HandshakeCounter
{
public:
    HandshakeCounter():
        mState(std::make_shared<State>())
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsHandshake =
            [state = mState](const std::string& url, long, std::string&)
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            ++state->counts[url];
            return false;
        };
    }

    ~HandshakeCounter()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsHandshake = nullptr;
    }

    HandshakeCounter(const HandshakeCounter&) = delete;
    HandshakeCounter& operator=(const HandshakeCounter&) = delete;

    unsigned count(const std::string& url) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        const auto it = mState->counts.find(url);
        return it == mState->counts.end() ? 0u : it->second;
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        std::map<std::string, unsigned> counts;
    };

    std::shared_ptr<State> mState;
};

// Pinned invalidations (onWsPinnedInvalidated) and ack-stall fires (onWsAckStallForceReconnect).
class EngineEventCounter
{
public:
    EngineEventCounter():
        mState(std::make_shared<State>())
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedInvalidated =
            [state = mState](const std::string& urlh, const char* reason)
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            state->invalidations.emplace_back(urlh, reason ? reason : "");
        };
        ::mega::globalMegaTestHooks.onWsAckStallForceReconnect =
            [state = mState](::mega::ws::WsConn*, ::mega::ws::WsPool*)
        {
            state->fires.fetch_add(1);
        };
    }

    ~EngineEventCounter()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedInvalidated = nullptr;
        ::mega::globalMegaTestHooks.onWsAckStallForceReconnect = nullptr;
    }

    EngineEventCounter(const EngineEventCounter&) = delete;
    EngineEventCounter& operator=(const EngineEventCounter&) = delete;

    unsigned invalidationsOf(const std::string& urlh) const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return static_cast<unsigned>(std::count_if(mState->invalidations.begin(),
                                                   mState->invalidations.end(),
                                                   [&urlh](const auto& e)
                                                   {
                                                       return e.first == urlh;
                                                   }));
    }

    unsigned invalidations() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        return static_cast<unsigned>(mState->invalidations.size());
    }

    unsigned fires() const
    {
        return mState->fires.load();
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        std::vector<std::pair<std::string, std::string>> invalidations;
        std::atomic<unsigned> fires{0};
    };

    std::shared_ptr<State> mState;
};

// ---------------------------------------------------------------------------------------------
// D6Tracker: open connections of completed pinned pools
// ---------------------------------------------------------------------------------------------

class D6Tracker
{
public:
    static constexpr long long kBoundMs = 7000;
    static constexpr long long kBackstopMs = 70000;

    struct Row
    {
        std::uint32_t fileno = 0;
        std::string urlh;
        long long frameMs = -1; // since the tracker's t0
        long long zeroOpenMs = -1; // first sample with 0 OPEN pinned connections on urlh
        bool siblingHeld = false; // another unfinished file references the URL at the frame
    };

    explicit D6Tracker(const CompletionFrameClock& clock):
        mClock(clock),
        mT0(Clock::now())
    {}

    // One E1 sample.
    void note(const Snapshot& s)
    {
        const auto now = Clock::now();
        for (const auto& f: s.files)
        {
            if (!f.urlh.empty() && f.hinted)
            {
                mUrlhOf[f.fileno] = f.urlh;
            }
        }
        const auto frames = mClock.frames();
        for (const auto& [fileno, when]: frames)
        {
            const auto u = mUrlhOf.find(fileno);
            if (u == mUrlhOf.end())
            {
                continue; // not a restored (pinned) file
            }
            auto& row = mRows[fileno];
            if (row.frameMs < 0)
            {
                row.fileno = fileno;
                row.urlh = u->second;
                row.frameMs = ms(when);
                row.siblingHeld = referencedByUnfinished(s, row.urlh, fileno, frames);
            }
            if (row.zeroOpenMs < 0 && openConnsOfUrlh(s, row.urlh, true) == 0)
            {
                row.zeroOpenMs = ms(now);
            }
        }
        // openPinnedIdle: OPEN connections on pinned pools no unfinished restored file references.
        unsigned idle = 0;
        for (const auto& p: s.pools)
        {
            if (p.pinned && p.openConns && !referencedByUnfinished(s, p.urlh, 0, frames))
            {
                idle += p.openConns;
            }
        }
        if (!frames.empty())
        {
            Clock::time_point last = frames.begin()->second;
            for (const auto& kv: frames)
            {
                last = std::max(last, kv.second);
            }
            if (now - last >= std::chrono::milliseconds(kBoundMs))
            {
                mMaxIdleAfterBound = std::max(mMaxIdleAfterBound, idle);
            }
        }
    }

    std::vector<Row> rows() const
    {
        std::vector<Row> out;
        for (const auto& kv: mRows)
        {
            out.push_back(kv.second);
        }
        return out;
    }

    // Every row resolved (0 open) or past the backstop, and the bound passed after the last frame.
    bool settled() const
    {
        const long long now = ms(Clock::now());
        long long lastFrame = -1;
        for (const auto& kv: mRows)
        {
            const Row& r = kv.second;
            lastFrame = std::max(lastFrame, r.frameMs);
            if (!r.siblingHeld && r.zeroOpenMs < 0 && now - r.frameMs < kBackstopMs)
            {
                return false;
            }
        }
        return lastFrame < 0 || now - lastFrame > kBoundMs + 1000;
    }

    // Lingers above the bound (rows still open count up to now) and the idle maximum.
    bool red(std::string& detail) const
    {
        const long long now = ms(Clock::now());
        std::ostringstream o;
        bool red = false;
        long long worst = 0;
        for (const auto& kv: mRows)
        {
            const Row& r = kv.second;
            if (r.siblingHeld)
            {
                continue;
            }
            const long long linger = (r.zeroOpenMs >= 0 ? r.zeroOpenMs : now) - r.frameMs;
            worst = std::max(worst, linger);
            red = red || linger > kBoundMs;
            o << " d6[" << r.urlh << "]=" << linger << (r.zeroOpenMs >= 0 ? "" : "+");
        }
        red = red || mMaxIdleAfterBound > 0;
        detail = "d6WorstMs=" + std::to_string(worst) +
                 " openPinnedIdleAfter7s=" + std::to_string(mMaxIdleAfterBound) + o.str();
        return red;
    }

private:
    long long ms(const Clock::time_point t) const
    {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t - mT0).count());
    }

    static bool referencedByUnfinished(const Snapshot& s,
                                       const std::string& urlh,
                                       const std::uint32_t except,
                                       const std::map<std::uint32_t, Clock::time_point>& frames)
    {
        // A file still in E1 without its completion frame references its URL, also once all its
        // bytes are confirmed: the completion comes on that pool, and D6 starts at the frame.
        for (const auto& f: s.files)
        {
            if (f.fileno != except && f.urlh == urlh && !frames.count(f.fileno))
            {
                return true;
            }
        }
        return false;
    }

    const CompletionFrameClock& mClock;
    Clock::time_point mT0;
    std::map<std::uint32_t, std::string> mUrlhOf;
    std::map<std::uint32_t, Row> mRows;
    unsigned mMaxIdleAfterBound = 0;
};

// ---------------------------------------------------------------------------------------------
// Integrity (MO) over restored files: level 1 on every completed file, level 2 on the first;
// "before" = the restore hook's key fingerprint (or the session-1 pick), "after" = E1 at a
// re-pick when the cell saw one.
// ---------------------------------------------------------------------------------------------

inline MoResult verifyRestoredFiles(::mega::MegaApi& api,
                                    RestartOracle& ro,
                                    RestoreDriver& d,
                                    const ScopedTransferRestoredRecorder* restored,
                                    const ScopedWsCellLogEcho* echo = nullptr,
                                    const std::map<int, Clock::time_point>& restartAt = {})
{
    MoResult r;
    for (const auto& f: d.files())
    {
        const auto fin = d.finishes().finish(f.name);
        if (!fin || fin->error != ::mega::API_OK)
        {
            r.ok = false;
            r.failures.push_back(f.name + " did not complete" +
                                 (fin ? " (error " + std::to_string(fin->error) + ")" : ""));
            (void)ro.integrity().recordMissing(f.path, "not_completed");
            continue;
        }
        if (restored)
        {
            if (const auto rec = restored->find(f.tag))
            {
                ro.recordBefore(*rec);
                if (!f.keyFp1.empty() && rec->keyFp != f.keyFp1)
                {
                    r.ok = false;
                    r.failures.push_back("RO1 " + f.name + " session-1 keyFp " + f.keyFp1 +
                                         " != restored " + rec->keyFp);
                }
            }
        }
        if (echo && !ro.hasBefore(f.tag))
        {
            // Picked and finished between two E1 samples: its dispatch keygen lines stand in.
            ro.recordBeforeFromKeygen(f.tag,
                                      echo->keygenLines("[Transfer] keygen path=dispatch tag=" +
                                                            std::to_string(f.tag) + " ",
                                                        {})
                                          .size());
        }
        std::unique_ptr<::mega::MegaNode> node{api.getNodeByHandle(fin->node)};
        const auto at = restartAt.find(f.tag);
        const auto v = ro.check(api,
                                f.tag,
                                node.get(),
                                f.path,
                                at == restartAt.end() ? nullptr : echo,
                                f.name,
                                at == restartAt.end() ? Clock::time_point{} : at->second);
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
        // RO 7 for the dispatch keygen line (L6), which names the tag, not the file.
        if (echo && at != restartAt.end())
        {
            const auto l6 =
                echo->keygenLines("keygen path=dispatch tag=" + std::to_string(f.tag) + " ",
                                  at->second);
            if (!l6.empty())
            {
                r.ok = false;
                r.failures.push_back(f.name +
                                     ": RO7 dispatch keygen after the restart: " + l6.front().text);
            }
        }
    }
    const auto run = ro.finish();
    if (!run.ok)
    {
        r.ok = false;
        for (const auto& x: run.failures)
        {
            r.failures.push_back(x);
        }
    }
    return r;
}

} // namespace mega::test::wsupload::restore::cellsa

#endif // MEGA_USE_WSUPLOAD && !NDEBUG
