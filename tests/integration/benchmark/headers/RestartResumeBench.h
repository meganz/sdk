/**
 * @file RestartResumeBench.h
 * @brief Restart-resume (RR) bench family (SDK-6775): what the WS restore cells
 *        (wsupload/SdkWsUploadRestore_test.cpp) and the HTTP-upload driver of a build without
 *        MEGA_USE_WSUPLOAD (benchmark/SdkRrLegacy_test.cpp) share, so both arms run the same
 *        session handling, measure the same comparable axes and write the same row.
 *
 *  - Environment, output and small API helpers (connections, client-thread barrier).
 *  - TransferRecorder: upload finishes and temporary errors by file name, for transfers restored
 *    without a per-transfer listener.
 *  - ScCatchupHold: holds the sc catch-up so the restore of cached transfers (which waits for the
 *    filesystem to be current) waits for the cell. Needs the debug test hooks.
 *  - SplitSession: the dedicated cache folder and account of one process of a two-process sample.
 *  - Process figures (RSS, peak RSS, CPU) and the Kendall tau of the completion order.
 *  - fetchUploadsByName: the client thread's view of the unfinished uploads.
 *  - ComparableAxesSampler: the axes measured the same way on the WS and the HTTP arm.
 *  - RrRow: one RR bench row (BENCHMARKS.md "Restart-resume (RR) family").
 *
 * Compiled in every build; the WS terms exist only with MEGA_USE_WSUPLOAD in Debug builds.
 */

#pragma once

#include "../stdfs.h"
#include "env_var_accounts.h"
#include "mega/logging.h"
#include "mega/testhooks.h"
#include "mega/utils.h"
#include "megaapi.h"
#include "megaapi_impl.h"
#include "SdkTest_test.h"
#include "wsupload/headers/WsOneShotHelper.h"

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)
#include "mega/wsupload.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace mega::test::rrbench
{

using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------------------------
// Environment and output
// ---------------------------------------------------------------------------------------------

inline std::string envStr(const char* name, const std::string& def = {})
{
    const char* v = std::getenv(name);
    return (v && *v) ? std::string{v} : def;
}

inline long long envInt(const char* name, const long long def)
{
    const std::string v = envStr(name);
    return v.empty() ? def : std::strtoll(v.c_str(), nullptr, 10);
}

inline long long msSince(const Clock::time_point t0)
{
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
}

// One line to the SDK log and to stdout.
inline void printLine(const std::string& line)
{
    static std::mutex m;
    LOG_info << line;
    std::lock_guard<std::mutex> g(m);
    std::cout << line << std::endl;
}

inline bool setMaxConnections(::mega::MegaApi& api, const int c)
{
    ::RequestTracker rt(&api);
    api.setMaxConnections(c, &rt);
    return rt.waitForResult(60) == ::mega::API_OK;
}

// Client-thread round trip: everything posted before it has run.
inline bool clientBarrier(::mega::MegaApi& api, const int timeoutSeconds = 30)
{
    bool done = false;
    return ::mega::test::wsupload::runOnClientThreadWithResult<bool>(
               api,
               done,
               timeoutSeconds,
               [](::mega::MegaClient*, std::shared_ptr<std::promise<bool>> promise)
               {
                   promise->set_value(true);
               }) &&
           done;
}

// ---------------------------------------------------------------------------------------------
// Finishes and temporary errors by file name
// ---------------------------------------------------------------------------------------------

class TransferRecorder: public ::mega::MegaTransferListener
{
public:
    struct Finish
    {
        int error = ::mega::API_OK;
        ::mega::MegaHandle node = ::mega::INVALID_HANDLE;
        int tag = 0;
        Clock::time_point when;
    };

    struct TempError
    {
        Clock::time_point t;
        std::string key; // the error code
    };

    void onTransferFinish(::mega::MegaApi*, ::mega::MegaTransfer* t, ::mega::MegaError* e) override
    {
        if (!t || t->getType() != ::mega::MegaTransfer::TYPE_UPLOAD || !t->getFileName())
        {
            return;
        }
        Finish f;
        f.error = e ? e->getErrorCode() : ::mega::API_OK;
        f.node = t->getNodeHandle();
        f.tag = t->getTag();
        f.when = Clock::now();
        std::lock_guard<std::mutex> g(mMutex);
        mFinish[t->getFileName()] = f;
    }

    void onTransferTemporaryError(::mega::MegaApi*,
                                  ::mega::MegaTransfer* t,
                                  ::mega::MegaError* e) override
    {
        if (!t || t->getType() != ::mega::MegaTransfer::TYPE_UPLOAD || !t->getFileName())
        {
            return;
        }
        std::lock_guard<std::mutex> g(mMutex);
        mTempErrors[t->getFileName()].push_back(
            {Clock::now(), std::to_string(e ? e->getErrorCode() : 0)});
    }

    std::optional<Finish> finish(const std::string& name) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mFinish.find(name);
        return it == mFinish.end() ? std::nullopt : std::optional<Finish>(it->second);
    }

    bool completedOk(const std::string& name) const
    {
        const auto f = finish(name);
        return f && f->error == ::mega::API_OK;
    }

    // Names among `names` that finished with API_OK.
    std::size_t completed(const std::vector<std::string>& names) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        std::size_t n = 0;
        for (const auto& name: names)
        {
            const auto it = mFinish.find(name);
            n += (it != mFinish.end() && it->second.error == ::mega::API_OK) ? 1u : 0u;
        }
        return n;
    }

    std::optional<Clock::time_point> firstCompletion(const std::vector<std::string>& names) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        std::optional<Clock::time_point> first;
        for (const auto& name: names)
        {
            const auto it = mFinish.find(name);
            if (it != mFinish.end() && it->second.error == ::mega::API_OK &&
                (!first || it->second.when < *first))
            {
                first = it->second.when;
            }
        }
        return first;
    }

    std::optional<Clock::time_point> lastCompletion(const std::vector<std::string>& names) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        std::optional<Clock::time_point> last;
        for (const auto& name: names)
        {
            const auto it = mFinish.find(name);
            if (it != mFinish.end() && it->second.error == ::mega::API_OK &&
                (!last || it->second.when > *last))
            {
                last = it->second.when;
            }
        }
        return last;
    }

    std::vector<TempError> tempErrors(const std::string& name) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mTempErrors.find(name);
        return it == mTempErrors.end() ? std::vector<TempError>{} : it->second;
    }

private:
    mutable std::mutex mMutex;
    std::map<std::string, Finish> mFinish;
    std::map<std::string, std::vector<TempError>> mTempErrors;
};

// Holds the sc catch-up (every "?sn=" request answered -3 locally) so the transfer restore waits
// until the cell applied C, the cap and its seams.
class ScCatchupHold
{
public:
    explicit ScCatchupHold(::mega::MegaApi& api):
        mApi(api),
        mState(std::make_shared<State>())
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        mPrevious = ::mega::globalMegaTestHooks.onHttpReqPost;
        ::mega::globalMegaTestHooks.onHttpReqPost =
            [state = mState, previous = mPrevious](::mega::HttpReq* req) -> bool
        {
            if (previous && previous(req))
            {
                return true;
            }
            if (!req || !state->armed.load() || req->posturl.find("?sn=") == std::string::npos)
            {
                return false;
            }
            req->in = "-3"; // API_EAGAIN
            req->httpstatus = 200;
            req->contentlength = static_cast<::m_off_t>(req->in.size());
            req->bufpos = req->contentlength;
            req->status = ::mega::REQ_SUCCESS;
            return true;
        };
    }

    ~ScCatchupHold()
    {
        mState->armed.store(false);
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onHttpReqPost = std::move(mPrevious);
    }

    ScCatchupHold(const ScCatchupHold&) = delete;
    ScCatchupHold& operator=(const ScCatchupHold&) = delete;

    void release()
    {
        if (mState->armed.exchange(false))
        {
            mApi.retryPendingConnections();
        }
    }

private:
    struct State
    {
        std::atomic<bool> armed{true};
    };

    ::mega::MegaApi& mApi;
    std::shared_ptr<State> mState;
    std::function<bool(::mega::HttpReq*)> mPrevious;
};

// Split mode (two processes): a dedicated cache folder and account (env index R6775_ACCOUNT,
// default 2), never the fixture's accounts (whose Cleanup() purges the cloud drive).
class SplitSession
{
public:
    SplitSession(::SdkTest& t, fs::path dir):
        mT(t),
        mDir(std::move(dir)),
        mOldCwd(fs::current_path())
    {}

    ~SplitSession()
    {
        if (!mT.megaApi.empty() && mT.megaApi[0])
        {
            if (!mKeep && mT.megaApi[0]->isLoggedIn())
            {
                ::RequestTracker rt(mT.megaApi[0].get());
                mT.megaApi[0]->logout(false, &rt);
                (void)rt.waitForResult(120);
            }
            mT.megaApi[0].reset();
            mT.mApi[0].megaApi = nullptr;
        }
        std::error_code ec;
        fs::current_path(mOldCwd, ec);
    }

    SplitSession(const SplitSession&) = delete;
    SplitSession& operator=(const SplitSession&) = delete;

    void configure(const bool login)
    {
        std::error_code ec;
        fs::create_directories(mDir, ec);
        fs::current_path(mDir);
        const auto acct = static_cast<std::size_t>(envInt("R6775_ACCOUNT", 2));
        const auto [email, pwd] = getEnvVarAccounts().getVarValues(acct);
        ASSERT_FALSE(email.empty() || pwd.empty()) << "account " << acct << " not in the env";
        mT.megaApi.resize(1);
        mT.mApi.resize(1);
        ASSERT_NO_FATAL_FAILURE(mT.configureTestInstance(0, email, pwd, true));
        if (login)
        {
            auto lt = mT.asyncRequestLogin(0, email.c_str(), pwd.c_str());
            ASSERT_EQ(::mega::API_OK, lt->waitForResult()) << "login failed";
            auto ft = mT.asyncRequestFetchnodes(0u);
            ASSERT_EQ(::mega::API_OK, ft->waitForResult()) << "fetchnodes failed";
        }
    }

    // The stage phase leaves the session logged in (hard quit) for process 2.
    void keep()
    {
        mKeep = true;
    }

    const fs::path& dir() const
    {
        return mDir;
    }

private:
    ::SdkTest& mT;
    fs::path mDir;
    fs::path mOldCwd;
    bool mKeep = false;
};

// ---------------------------------------------------------------------------------------------
// Process figures
// ---------------------------------------------------------------------------------------------

struct ProcMem
{
    long long rssKb = -1;
    long long hwmKb = -1;
    long long userCpuMs = -1;
    long long sysCpuMs = -1;
};

inline ProcMem readProcMem()
{
    ProcMem m;
#ifdef __linux__
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line))
    {
        if (line.rfind("VmRSS:", 0) == 0)
        {
            m.rssKb = std::strtoll(line.c_str() + 6, nullptr, 10);
        }
        else if (line.rfind("VmHWM:", 0) == 0)
        {
            m.hwmKb = std::strtoll(line.c_str() + 6, nullptr, 10);
        }
    }
#endif
#ifndef _WIN32
    ::rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0)
    {
        m.userCpuMs = static_cast<long long>(ru.ru_utime.tv_sec) * 1000 +
                      static_cast<long long>(ru.ru_utime.tv_usec) / 1000;
        m.sysCpuMs = static_cast<long long>(ru.ru_stime.tv_sec) * 1000 +
                     static_cast<long long>(ru.ru_stime.tv_usec) / 1000;
    }
#endif
    return m;
}

// Single-process fallback (Linux): VmHWM restarts at the release point.
inline void resetPeakRss()
{
#ifdef __linux__
    std::ofstream("/proc/self/clear_refs") << "5";
#endif
}

// Kendall tau between the queue order and the completion order of the completed files.
inline double kendallTau(const std::vector<std::pair<std::size_t, Clock::time_point>>& done)
{
    long long concordant = 0;
    long long discordant = 0;
    for (std::size_t i = 0; i < done.size(); ++i)
    {
        for (std::size_t j = i + 1; j < done.size(); ++j)
        {
            const bool queue = done[i].first < done[j].first;
            const bool finish = done[i].second < done[j].second;
            (queue == finish ? concordant : discordant) += 1;
        }
    }
    const long long pairs = concordant + discordant;
    return pairs ? static_cast<double>(concordant - discordant) / static_cast<double>(pairs) : 1.0;
}

// ---------------------------------------------------------------------------------------------
// Quit point of a staged file (the same on every arm)
// ---------------------------------------------------------------------------------------------

// Confirmed bytes move in whole chunks on both arms (an HTTP request covers whole chunks, a WS
// chunk is credited when acked). A staged file's registered quit point is the first chunk boundary
// at or above PRE; it may end one chunk later (a WS chunk already being sent when the file was
// paused is still credited). Outside [lo, hi] the staging is INVALID_STAGING.
struct QuitPointWindow
{
    ::m_off_t lo = 0;
    ::m_off_t hi = 0;
};

inline QuitPointWindow quitPointWindow(const ::m_off_t pre, const ::m_off_t size)
{
    QuitPointWindow w;
    if (pre <= 0)
    {
        return w;
    }
    w.lo = ::mega::ChunkedHash::chunkfloor(pre) == pre ? pre :
                                                         ::mega::ChunkedHash::chunkceil(pre, size);
    w.hi = w.lo < size ? ::mega::ChunkedHash::chunkceil(w.lo, size) : w.lo;
    return w;
}

// Empty if `quitPoint` of file `index` is in its window; else the INVALID_STAGING reason.
inline std::string quitPointViolation(const std::size_t index,
                                      const ::m_off_t quitPoint,
                                      const ::m_off_t pre,
                                      const ::m_off_t size)
{
    const auto w = quitPointWindow(pre, size);
    if (pre <= 0 || (quitPoint >= w.lo && quitPoint <= w.hi))
    {
        return {};
    }
    return "file " + std::to_string(index) + " quit point " + std::to_string(quitPoint) +
           " outside [" + std::to_string(w.lo) + ", " + std::to_string(w.hi) + "]";
}

// Staging rates around the quit point: the file being filled runs alone at kQuitFillBps (an HTTP
// request then covers one chunk near the target; a WS cell may run at its fill rate until
// kQuitSlowZone below the target), and after the fill every file is resumed under kQuitCapBps,
// so no further chunk completes before the quit.
inline constexpr long long kQuitFillBps = 1000000;
inline constexpr ::m_off_t kQuitSlowZone = 2 * 1024 * 1024;
inline constexpr long long kQuitCapBps = 16000;

// ---------------------------------------------------------------------------------------------
// Uploads on the client thread
// ---------------------------------------------------------------------------------------------

struct UploadState
{
    int tag = 0;
    int state = 0; // transferstate_t, the value MegaTransfer::getState() reports
    ::m_off_t confirmed = 0; // Transfer::progresscompleted
    ::m_off_t size = 0;
};

// The unfinished uploads (queued, active or paused) by local file name (leaf). False on a
// client-thread timeout.
inline bool fetchUploadsByName(::mega::MegaApi& api,
                               std::map<std::string, UploadState>& out,
                               const int timeoutSeconds = 30)
{
    return ::mega::test::wsupload::runOnClientThreadWithResult<std::map<std::string, UploadState>>(
        api,
        out,
        timeoutSeconds,
        [](::mega::MegaClient* client,
           std::shared_ptr<std::promise<std::map<std::string, UploadState>>> promise)
        {
            std::map<std::string, UploadState> uploads;
            if (client)
            {
                for (const auto& entry: client->multi_transfers[::mega::PUT])
                {
                    const ::mega::Transfer* t = entry.second;
                    if (!t || t->finished)
                    {
                        continue;
                    }
                    // A queued HTTP upload gets its localfilename only when it is dispatched:
                    // name it by its file's local name until then.
                    const ::mega::LocalPath path =
                        !t->localfilename.empty() ? t->localfilename :
                        !t->files.empty()         ? t->files.front()->getLocalname() :
                                                    ::mega::LocalPath();
                    UploadState u;
                    u.tag = t->tag;
                    u.state = static_cast<int>(t->state);
                    u.confirmed = t->progresscompleted;
                    u.size = t->size;
                    uploads[path.leafName().toPath(false)] = u;
                }
            }
            promise->set_value(std::move(uploads));
        });
}

// ---------------------------------------------------------------------------------------------
// Comparable axes: measured the same way on the WS and the HTTP arm
// ---------------------------------------------------------------------------------------------

// One client-thread walk per period (default 1 s), from start() to stop():
//  - activeFiles: uploads in STATE_ACTIVE (Transfer::state, the state getTransfers reports);
//  - filesWithProgress: uploads whose confirmed bytes (Transfer::progresscompleted) advanced
//    since the previous walk;
//  - connsInUse: the connections of every upload TransferSlot (HTTP upload) plus the OPEN
//    connections of the WS upload engine's pools (WS upload; Debug builds). Each term is
//    structurally 0 on the other arm.
// Each walk is logged as one "[RR_AXES]" line.
class ComparableAxesSampler
{
public:
    struct Summary
    {
        unsigned samples = 0;
        unsigned timeouts = 0;
        unsigned activeFilesMax = 0;
        unsigned filesWithProgressMax = 0;
        unsigned connsInUseMax = 0;
    };

    ComparableAxesSampler(::mega::MegaApi& api,
                          std::string cell,
                          const std::chrono::milliseconds period = std::chrono::milliseconds(1000)):
        mApi(api),
        mCell(std::move(cell)),
        mPeriod(period)
    {}

    ~ComparableAxesSampler()
    {
        stop();
    }

    ComparableAxesSampler(const ComparableAxesSampler&) = delete;
    ComparableAxesSampler& operator=(const ComparableAxesSampler&) = delete;

    void start()
    {
        std::lock_guard<std::mutex> g(mMutex);
        if (mThread.joinable())
        {
            return;
        }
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

    Summary summary() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mSummary;
    }

private:
    struct Walk
    {
        unsigned activeFiles = 0;
        unsigned slotConns = 0;
        unsigned wsConns = 0;
        std::map<int, ::m_off_t> confirmedByTag;
    };

    static bool walk(::mega::MegaApi& api, Walk& out, const int timeoutSeconds)
    {
        return ::mega::test::wsupload::runOnClientThreadWithResult<Walk>(
            api,
            out,
            timeoutSeconds,
            [](::mega::MegaClient* client, std::shared_ptr<std::promise<Walk>> promise)
            {
                Walk w;
                if (client)
                {
                    for (const auto& entry: client->multi_transfers[::mega::PUT])
                    {
                        const ::mega::Transfer* t = entry.second;
                        if (!t || t->finished)
                        {
                            continue;
                        }
                        w.activeFiles += t->state == ::mega::TRANSFERSTATE_ACTIVE ? 1u : 0u;
                        w.confirmedByTag[t->tag] = t->progresscompleted;
                    }
                    for (const ::mega::TransferSlot* ts: client->tslots)
                    {
                        if (ts && ts->transfer && ts->transfer->type == ::mega::PUT &&
                            ts->connections > 0)
                        {
                            w.slotConns += static_cast<unsigned>(ts->connections);
                        }
                    }
#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)
                    if (client->wsEngine())
                    {
                        const auto s = client->wsEngine()->getRestoreSnapshotForTesting();
                        for (const auto& p: s.pools)
                        {
                            w.wsConns += p.openConns;
                        }
                    }
#endif
                }
                promise->set_value(std::move(w));
            });
    }

    void run()
    {
        const auto t0 = Clock::now();
        std::optional<Walk> prev;
        // The first walk is taken at start: a short run may end before one period.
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
            Walk w;
            if (!walk(mApi, w, 5))
            {
                std::lock_guard<std::mutex> g(mMutex);
                ++mSummary.timeouts;
                continue;
            }
            unsigned withProgress = 0;
            if (prev)
            {
                for (const auto& [tag, confirmed]: w.confirmedByTag)
                {
                    const auto it = prev->confirmedByTag.find(tag);
                    withProgress +=
                        (it != prev->confirmedByTag.end() && confirmed > it->second) ? 1u : 0u;
                }
            }
            const unsigned conns = w.slotConns + w.wsConns;
            std::ostringstream line;
            line << "[RR_AXES] cell=" << mCell << " tMs=" << msSince(t0)
                 << " activeFiles=" << w.activeFiles << " filesWithProgress=" << withProgress
                 << " connsInUse=" << conns << " slotConns=" << w.slotConns
                 << " wsConns=" << w.wsConns << " uploads=" << w.confirmedByTag.size();
            LOG_info << line.str();
            {
                std::lock_guard<std::mutex> g(mMutex);
                ++mSummary.samples;
                mSummary.activeFilesMax = std::max(mSummary.activeFilesMax, w.activeFiles);
                mSummary.filesWithProgressMax =
                    std::max(mSummary.filesWithProgressMax, withProgress);
                mSummary.connsInUseMax = std::max(mSummary.connsInUseMax, conns);
            }
            prev = std::move(w);
        }
    }

    ::mega::MegaApi& mApi;
    std::string mCell;
    std::chrono::milliseconds mPeriod;
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    bool mStop = false;
    std::thread mThread;
    Summary mSummary;
};

// ---------------------------------------------------------------------------------------------
// The RR bench row
// ---------------------------------------------------------------------------------------------

// The WS axes of a row. A row of the HTTP arm (wsEngine = false) reports every one of them as a
// structural 0 (no WS engine), never as missing; bounds.found is false there (no engine to read).
struct RrWsAxes
{
    bool found = false;
    int admissionVariant = 0;
    unsigned classes = 0;
    unsigned fires = 0;
    unsigned invalidations = 0;
    unsigned hwmPools = 0;
    unsigned hwmPinnedPools = 0;
    unsigned hwmAdmittedPerClass = 0;
    unsigned hwmHeadsPerClass = 0;
    unsigned hwmPinnedSending = 0;
    unsigned hwmPinnedUrlsWithWork = 0;
    unsigned hwmOpenConnsPinned = 0;
    unsigned hwmOpenConnsTotal = 0;
    unsigned hwmPoolsWithOpenConns = 0;
    unsigned maxOpenPinnedWaiting = 0;
    long long handoffGapMsMedian = 0; // -1 on a WS row: no admitted file was measured
    // MassNotify-relevant counters of the process (-1 on a WS row: not read): pool refreshes, the
    // peak of outstanding WS preflight requests and of the WS -> client action queue depth.
    long long refreshes = 0;
    long long preflightPeak = 0;
    long long actionQueuePeak = 0;
};

// One RR bench row: the aggregator axes, the explicit cell id that tells the restore cell from its
// fresh twin, the cell's own fields, the comparable axes and the WS axes (+ the `bounds` block).
struct RrRow
{
    std::string rrCell; // the RR cell (GRestore, G8, RFast, RSlow, ...)
    std::string twin; // restore | fresh
    std::string phase; // restore (process 2) | both (one process)
    std::string cell; // the gtest cell that wrote the row
    std::string arm;
    int n = 0;
    int c = 0;
    std::size_t s = 0;
    std::size_t pre = 0;
    long long durationMs = 0; // release (or the first start) to the last completion / window end
    long long bytes = 0; // bytes of the completed files uploaded after the quit point
    std::size_t completed = 0;
    long long ttfcMs = -1;
    double kendallTau = 1.0;
    ProcMem atRelease;
    ProcMem atEnd;
    ComparableAxesSampler::Summary axes;
    std::string d6;
    bool mo = true;
    bool wsEngine = false;
    RrWsAxes ws;
    // Confirmed bytes of each staged file at the quit (process 1), in file order; 0 for a file
    // never staged (fresh twin). quitPointTarget = the window's lower bound for (PRE, S).
    std::vector<long long> quitPointBytes;
    long long quitPointTarget = 0;
    std::string extra; // cell-specific `,"key":value` pairs, appended as they are

    std::string json() const
    {
        const double kibps = durationMs > 0 ? static_cast<double>(bytes) / 1024.0 * 1000.0 /
                                                  static_cast<double>(durationMs) :
                                              0.0;
        std::ostringstream o;
        o << "{\"schema_version\":3,\"name\":\"RR_" << rrCell << "\",\"cell_id\":\"RR_" << rrCell
          << ":" << twin << "\",\"rr_cell\":\"" << rrCell << "\",\"rr_twin\":\"" << twin
          << "\",\"direction\":\"upload\",\"file_size_mib\":" << s / (1024 * 1024)
          << ",\"connections\":" << c << ",\"duration_ms\":" << durationMs
          << ",\"aggregate_kbps\":" << kibps
          << ",\"user_cpu_ms\":" << (atEnd.userCpuMs - atRelease.userCpuMs)
          << ",\"sys_cpu_ms\":" << (atEnd.sysCpuMs - atRelease.sysCpuMs) << ",\"phase\":\"" << phase
          << "\",\"cell\":\"" << cell << "\",\"twin\":\"" << twin << "\",\"arm\":\"" << arm
          << "\",\"N\":" << n << ",\"C\":" << c << ",\"S\":" << s << ",\"PRE\":" << pre
          << ",\"completed\":" << completed << ",\"ttfc_ms\":" << ttfcMs
          << ",\"wall_ms\":" << durationMs
          << ",\"goodput_Bps\":" << (durationMs > 0 ? bytes * 1000 / durationMs : 0)
          << ",\"kendall_tau\":" << kendallTau << ",\"rss_at_release_kb\":" << atRelease.rssKb
          << ",\"rss_end_kb\":" << atEnd.rssKb
          << ",\"rss_delta_kb\":" << (atEnd.rssKb - atRelease.rssKb)
          << ",\"rss_max_kb\":" << atEnd.hwmKb << ",\"activeFilesMax\":" << axes.activeFilesMax
          << ",\"filesWithProgressMax\":" << axes.filesWithProgressMax
          << ",\"connsInUseMax\":" << axes.connsInUseMax << ",\"axesSamples\":" << axes.samples
          << ",\"d6\":\"" << d6 << "\",\"mo\":" << (mo ? "true" : "false")
          << ",\"wsEngine\":" << (wsEngine ? 1 : 0) << ",\"fires\":" << ws.fires
          << ",\"invalidations\":" << ws.invalidations << ",\"hwmPools\":" << ws.hwmPools
          << ",\"hwmPinnedPools\":" << ws.hwmPinnedPools
          << ",\"wsOpenConns\":" << ws.hwmOpenConnsTotal
          << ",\"handoffGapMsMedian\":" << ws.handoffGapMsMedian
          << ",\"maxOpenPinnedWaiting\":" << ws.maxOpenPinnedWaiting
          << ",\"hwmOpenConnsPinned\":" << ws.hwmOpenConnsPinned
          << ",\"hwmOpenConnsTotal\":" << ws.hwmOpenConnsTotal
          << ",\"hwmPoolsWithOpenConns\":" << ws.hwmPoolsWithOpenConns
          << ",\"hwmAdmittedPerClass\":" << ws.hwmAdmittedPerClass
          << ",\"hwmPinnedUrlsWithWork\":" << ws.hwmPinnedUrlsWithWork
          << ",\"classes\":" << ws.classes << ",\"refreshes\":" << ws.refreshes
          << ",\"preflight_peak\":" << ws.preflightPeak
          << ",\"action_queue_peak\":" << ws.actionQueuePeak
          << ",\"quit_point_target_bytes\":" << quitPointTarget << ",\"quit_point_bytes\":[";
        for (std::size_t i = 0; i < quitPointBytes.size(); ++i)
        {
            o << (i ? "," : "") << quitPointBytes[i];
        }
        o << "]" << extra << ",\"bounds\":{\"found\":" << (ws.found ? "true" : "false")
          << ",\"admissionVariant\":" << ws.admissionVariant << ",\"classes\":" << ws.classes
          << ",\"hwmAdmittedPerClass\":" << ws.hwmAdmittedPerClass
          << ",\"hwmHeadsPerClass\":" << ws.hwmHeadsPerClass
          << ",\"hwmPinnedSending\":" << ws.hwmPinnedSending
          << ",\"hwmPinnedUrlsWithWork\":" << ws.hwmPinnedUrlsWithWork
          << ",\"hwmOpenConnsPinned\":" << ws.hwmOpenConnsPinned
          << ",\"hwmOpenConnsTotal\":" << ws.hwmOpenConnsTotal
          << ",\"hwmPoolsWithOpenConns\":" << ws.hwmPoolsWithOpenConns
          << ",\"maxOpenPinnedWaiting\":" << ws.maxOpenPinnedWaiting
          << ",\"handoffGapMsMedian\":" << ws.handoffGapMsMedian << "}}";
        return o.str();
    }
};

// Prints the row with the [R6775_GCELL] prefix and appends it as one JSON line to
// R6775_OUT_JSON.
inline void writeRow(const RrRow& row)
{
    const std::string json = row.json();
    printLine("[R6775_GCELL] " + json);
    const std::string out = envStr("R6775_OUT_JSON");
    if (!out.empty())
    {
        std::ofstream(out, std::ios::app) << json << "\n";
    }
}

} // namespace mega::test::rrbench
