/**
 * @file src/transfer/ws/ws_pool_mgr.cpp
 * @brief WsPoolMgr lifecycle bodies — split out of wsupload.cpp.
 *
 *        Bodies hosted here:
 *
 *          - ctor / dtor
 *          - bumpLastNetRead / bumpAllPools
 *          - markPoolRetiring / poolHasNoWork / cleanupRetiringPools
 *          - applyRefreshBackoff
 *          - pinnedPoolHasReference / retireUnusedPinnedPools
 *          - checkPools
 *          - refreshPools
 *          - applyRefreshedUrls
 *          - pinnedPoolConnectionLimit
 *
 *        WsPoolMgr::curlIO and WsPoolMgr::ensurePinnedPool live in the sibling
 *        TU src/transfer/ws/ws_curl.cpp.
 *
 *        Includes:
 *          - mega/transfer/ws/ws_pool_mgr.h for the WsPoolMgr declaration.
 *          - mega/transfer/ws/wsupload_internal.h for the WsPool / SteadyTime
 *            / WSUPLOAD_TRACE cluster.
 *          - mega/transfer/ws/wsupload_engine.h for the full
 *            UploadEngine::Impl definition (needed by methods that dereference
 *            Impl members).
 *          - mega/transfer/ws/ws_upload_file.h for the WsUploadFile complete
 *            type (used by pinnedPoolHasReference, retireUnusedPinnedPools,
 *            refreshPools' wsPostToClientThread captures and applyRefreshedUrls
 *            via poolHasNoWork).
 *          - mega/commands_ws.h for CommandUSCForWsUpload used by refreshPools.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the rules set forth in the Terms of Service.
 *
 * @copyright Simplified (2-clause) BSD License.
 */

#ifdef MEGA_USE_WSUPLOAD

#include "mega/transfer/ws/ws_pool_mgr.h"

// File-internal types shared with wsupload.cpp (WsPool, SteadyTime,
// WSUPLOAD_TRACE, etc.). SDK-internal architecture header.
#include "mega/transfer/ws/wsupload_internal.h"

// Full WsUploadFile definition. Used by the bodies below
// (pinnedPoolHasReference dereferences uf->mPool / uf->sessionUrlHint(),
// retireUnusedPinnedPools through pinnedPoolHasReference, applyRefreshedUrls
// indirectly via poolHasNoWork → pool.mUploadingFile).
#include "mega/transfer/ws/ws_upload_file.h"

// DEBUG_TEST_HOOK_WS_ACKSTALL_FORCE_RECONNECT (ack-stall watchdog firing counter for tests).
#include "mega/testhooks.h"

// Full UploadEngine::Impl definition. Needed by bodies that dereference
// mImpl-> / impl. members (refreshPools posts captures using
// mImpl->{client.wsPostToClientThread, instanceId, stopping};
// applyRefreshedUrls reads impl.poolConnectionLimit() via mImpl;
// retireUnusedPinnedPools / checkPools read impl.currentTime).
// `mega/transfer/ws/wsupload_engine.h` transitively pulls in
// `mega/transfer/ws/ws_upload_file.h` and `mega/megaapp.h` so the inline Impl
// bodies see MegaApp complete; the explicit `ws_upload_file.h` include above
// is kept for clarity (same pattern used in ws_conn.cpp).
#include "mega/transfer/ws/wsupload_engine.h"

#include "mega/commands_ws.h" // CommandUSCForWsUpload (refreshPools)
#include "mega/logging.h"
#include "mega/megaclient.h" // MegaClient::wsPostToClientThread / queueCommand / wsEngine

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <curl/curl.h>

namespace mega
{
namespace ws
{

// Forward decl of the TU-local chunk-size lookup defined in wsupload.cpp (same
// pattern as ws_pool.cpp) — the S15 frozen-progress watchdog arm scales its window
// to the starving file's next fresh-chunk size.
int chunkSizeAtPosition(m_off_t pos);

// ---------- Pool manager (USC refresh + cURL multi) ----------
// struct WsPoolMgr is declared in include/mega/transfer/ws/ws_pool_mgr.h.
// All method bodies except curlIO / ensurePinnedPool (ws_curl.cpp) live here.

WsPoolMgr::WsPoolMgr()
{
    curlm = curl_multi_init();
}

WsPoolMgr::~WsPoolMgr()
{
    if (curlm)
    {
        curl_multi_cleanup(curlm);
        curlm = nullptr;
    }
}

void WsPoolMgr::bumpLastNetRead(const dstime now)
{
    if (SteadyTime::difference(now, mLastNetRead) > 0)
        mLastNetRead = now;
}

void WsPoolMgr::bumpAllPools(const dstime now)
{
    for (auto& p: mPools)
    {
        p->mLastActive = now;
        p->mLastServerResponse = now;
    }
}

void WsPoolMgr::markPoolRetiring(WsPool& pool)
{
    if (pool.mRetiring)
    {
        return;
    }

    pool.mRetiring = true;
    pool.setPoolNumConn(0);
}

bool WsPoolMgr::poolHasNoWork(const WsPool& pool) const
{
    return (pool.mNumPoolFiles == 0) && (pool.mUploadingFile == nullptr) &&
           (pool.mNumChunksInFlight == 0) && pool.mToResend.empty();
}

void WsPoolMgr::cleanupRetiringPools()
{
    for (std::size_t i = mPools.size(); i-- > 0;)
    {
        if (mPools[i] && mPools[i]->mRetiring && !mPools[i]->stillActive())
        {
            LOG_info << "WsUpload: closing idle pool " << i << " (" << mPools[i]->mUrl << ")";
#ifndef NDEBUG
            // N4 fix: fold this pool's cumulative test-stats into the persistent accumulator
            // BEFORE erasing it, so getWsUploadStatsForTesting's aggregate (esp.
            // maxConnectionsWithInFlightSeen, the config==used proof) survives the refresh
            // that retired it. Same #ifndef NDEBUG gate as addWsUploadStatsForTesting.
            mPools[i]->addWsUploadStatsForTesting(mRetiredPoolStats);
#endif
            mPools.erase(mPools.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}

void WsPoolMgr::applyRefreshBackoff(Error e)
{
    ++mRefreshFailCount;
    // Protects the mRefreshFailCount - 1 expression below from wrap-around if a future
    // caller ever routes here without the increment above.
    assert(mRefreshFailCount > 0 && "mRefreshFailCount must be positive at this point");
    const unsigned count = mRefreshFailCount - 1;
    const unsigned exponent = std::min<unsigned>(count, 6);
    const dstime baseDelay = secondsToDs(10); // 10 seconds
    const dstime maxDelay = secondsToDs(10 * 60); // 10 minutes
    dstime backoff = baseDelay * (static_cast<dstime>(1) << exponent);
    if (backoff > maxDelay)
    {
        backoff = maxDelay;
    }
    mNextRefreshAttempt = SteadyTime::ds() + backoff;

    LOG_warn << "[WsPoolMgr::refreshPools] USC command failed: " << e
             << " [poolMgr=" << this << "]";
}

// ========== WsPoolMgr methods coupled to UploadEngine::Impl / WsUploadFile ==========
// Methods coupled to UploadEngine::Impl / WsUploadFile. Each method either
// dereferences `mImpl->X` / `impl.X` (needs the full `UploadEngine::Impl`
// from wsupload_engine.h) or touches `WsUploadFile` members (needs the full
// class from ws_upload_file.h). Both headers are included above.

bool WsPoolMgr::pinnedPoolHasReference(const WsPool& pool, const UploadEngine::Impl& impl) const
{
    for (const auto& entry: impl.files)
    {
        const auto& uf = entry.second;
        if (!uf)
        {
            continue;
        }

        if (uf->mPool == &pool || uf->sessionUrlHint() == pool.mUrl)
        {
            return true;
        }
    }

    return false;
}

void WsPoolMgr::retireUnusedPinnedPools(UploadEngine::Impl& impl)
{
    for (std::size_t i = mPools.size(); i-- > 0;)
    {
        WsPool* const pool = mPools[i].get();
        if (!pool || !pool->mPinned || pool->mRetiring)
        {
            continue;
        }

        const bool hasReference = pinnedPoolHasReference(*pool, impl);
        const bool hasNoWork = poolHasNoWork(*pool);
        const bool idleLongEnough =
            SteadyTime::difference(impl.currentTime, pool->mLastActive) > POOLCONNKEEPALIVE;

        if (!hasReference && hasNoWork && idleLongEnough)
        {
            markPoolRetiring(*pool);
        }
    }
}

void WsPoolMgr::checkPools(UploadEngine::Impl& impl)
{
    // update last net read from pools
    for (std::size_t i = mPools.size(); i-- > 0;)
    {
        if (SteadyTime::difference(mPools[i]->mLastServerResponse, mLastNetRead) > 0)
            mLastNetRead = mPools[i]->mLastServerResponse;
    }

    // close idle retiring pools
    retireUnusedPinnedPools(impl);

    cleanupRetiringPools();

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // Deterministic silent-byte-shortfall repro (SDK-6298 F-2): let a test remove ONE in-flight
    // entry — the first fileno the hook accepts — WITHOUT crediting or re-queuing it, simulating
    // the mChunksInFlight bookkeeping race that strands a chunk's server-ack as an orphan and
    // freezes confirmedBytes one chunk short. Runs under uploadMutex (checkPools contract), so
    // mConns / mChunksInFlight are stable. The chunk's data was already written to the wire, so
    // the server still holds it (its ack, now orphaned, lands on ws_conn.cpp's not-in-flight
    // early-return); the file wedges once its remaining chunks confirm and mHeadPos == size.
    {
        bool purgedForTest = false;
        for (const auto& pptr: mPools)
        {
            if (purgedForTest)
                break;
            if (!pptr)
                continue;
            for (WsConn* const conn: pptr->mConns)
            {
                if (purgedForTest)
                    break;
                if (!conn)
                    continue;
                for (auto it = conn->mChunksInFlight.begin(); it != conn->mChunksInFlight.end();
                     ++it)
                {
                    bool wantPurge = false;
                    DEBUG_TEST_HOOK_WS_PURGE_INFLIGHT(it->first.fileno, wantPurge);
                    if (wantPurge)
                    {
                        LOG_warn << "[WsPoolMgr::checkPools] TEST HOOK purging in-flight entry "
                                    "without credit/resend [fileno="
                                 << it->first.fileno << " pos=" << it->first.pos
                                 << " len=" << it->first.len
                                 << "] (silent-byte-shortfall repro) [pool = " << pptr.get()
                                 << "] [conn = " << conn << "]";
                        conn->mChunksInFlight.erase(it);
                        if (pptr->mNumChunksInFlight > 0)
                            --pptr->mNumChunksInFlight;
                        purgedForTest = true;
                        break;
                    }
                }
            }
        }
    }
#endif

    // ENGINE-wide newest inbound stamp (fu8 S11 F11): the ack-stall gate below keys on this.
    // Pool-level staleness is the wrong granularity — capped links starve WHOLE small pools
    // (QaMixed: 42 files across 12-20 concurrent pools at 1 Mbit), so a per-pool gate still
    // fired 100+ times/30min under ge-model bursty loss and halved the bytes (S11 A/B). If
    // ANY pool is receiving server frames, the link and server are alive and a starved conn
    // should wait its turn rather than burn a 500ms-RTT reconnect; only engine-wide inbound
    // silence (swallowed acks, link collapse, the S9 P6 zombie wedge, real outages) marks a
    // true hang. Deliberately NOT pool->mLastActive (refresh's bumpAllPools freshens that
    // every 20-30s — the self-disarm class F8 removed).
    dstime engineNewestInboundDs = 0;
    for (const auto& pptr: mPools)
    {
        if (!pptr)
            continue;
        for (WsConn* const conn: pptr->mConns)
        {
            if (conn &&
                conn->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                const dstime li = conn->mLastInboundFrameDs.load(std::memory_order_relaxed);
                if (li > engineNewestInboundDs)
                    engineNewestInboundDs = li;
            }
        }
    }

    // S16 R1 constraint: keep a reconnecting pool's budget-FIFO ticket ALIVE. The idle-retire
    // reconnect is sub-second on a clean network, but a loss-profile handshake (45 s adaptive
    // timeout + backoff) blocks the pool worker past the 10 s waiter staleness
    // (kBudgetWaiterStaleDs) — expiring the ticket would send the pool to the FIFO BACK, the
    // exact starvation the retire exists to break. A pool mid-connect is ASKING by
    // definition; refresh its waiter stamp. No-op uncapped (waiters only exist under caps).
    if (impl.mMaxUploadSpeed > 0 && !impl.mBudgetWaiters.empty())
    {
        for (const auto& pptr: mPools)
        {
            if (!pptr || pptr->mConnectingCount <= 0)
                continue;
            for (auto& w: impl.mBudgetWaiters)
            {
                if (w.key == static_cast<const void*>(pptr.get()))
                {
                    w.lastAskDs = impl.currentTime;
                    break;
                }
            }
        }
    }

    // S16 unconditional engine-level budget/waiter dump ([WsBudget], ~5 s cadence). Emitted
    // only in capped mode and only while the budget economy is non-idle, so uncapped runs and
    // idle capped clients produce ZERO lines. This is the r5 refuter's mandatory
    // instrumentation: the only budget dump before S16 was the RESEND-STALL stage-1 line,
    // which is structurally unreachable inside the 90 s CI windows at low caps (its
    // cap-scaled window is up to 300 s at 1 MiB/10,485 B/s) — so every capped wedge shipped
    // with the budget state invisible.
    if (impl.mMaxUploadSpeed > 0 &&
        (impl.mUploadBudget != 0 || !impl.mBudgetWaiters.empty()) &&
        SteadyTime::difference(impl.currentTime, impl.mBudgetDumpNextDs) >= 0)
    {
        // Ages clamped at 0: waiter/accrual stamps are SteadyTime::ds()-fresh while
        // impl.currentTime lags by up to one manager pass (~5ds) — a negative age here is
        // clock skew, not time travel.
        std::string waiters;
        for (const auto& w: impl.mBudgetWaiters)
        {
            waiters += " {key=";
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%p", w.key);
            waiters += buf;
            waiters += " bytes=" + std::to_string(w.bytes) +
                       " askAgeDs=" + std::to_string(std::max<dstime>(
                           0, SteadyTime::difference(impl.currentTime, w.lastAskDs))) + "}";
        }
        LOG_debug << "[WsBudget] budget=" << impl.mUploadBudget
                  << " cap=" << impl.mMaxUploadSpeed
                  << " accrualAgeDs=" << std::max<dstime>(
                         0, SteadyTime::difference(impl.currentTime, impl.mUploadBudgetLastDs))
                  << " waiters=" << impl.mBudgetWaiters.size() << waiters;
        constexpr dstime kBudgetDumpPeriodDs = 50; // 5 s
        impl.mBudgetDumpNextDs = impl.currentTime + kBudgetDumpPeriodDs;
    }

    // trim connections / refresh stale or stalled pools
    for (std::size_t i = mPools.size(); i-- > 0;)
    {
        WsPool* const pool = mPools[i].get();
        if (!pool)
        {
            continue;
        }

        const bool hasPoolWork = pool->mNumPoolFiles || pool->mUploadingFile ||
                                 pool->mNumChunksInFlight || !pool->mToResend.empty();
        const bool pinnedHasReference = pool->mPinned && pinnedPoolHasReference(*pool, impl);
        const bool shouldScaleUp = !pool->mRetiring && (hasPoolWork || pinnedHasReference);
        // Connection-count ceiling: a DATASET pool (>= 2 bound files, sticky across dispatcher
        // trickle-feed flaps via mDatasetSeen) gets the dataset limit unconditionally (the WS
        // engine cannot see TCP-absorbed loss, so that bump is NOT loss-gated); a lone-small-
        // file pool widens toward kLossBoostedConnLimit only after observing a REAL drop
        // (mLossObserved). Clean single-file pools return poolConnectionLimit() -> byte-
        // identical scale-up.
        unsigned char targetConnLimit = pool->lossBoostedConnLimitLocked(impl);

        // Global concurrency ceiling (A24): bound the SUM of boosted connections across pools
        // so several concurrent size-class pools cannot each reach K and blow the RSS budget.
        // Reads LIVE per-pool counts, so it is cross-tick correct (a pool that scaled up on a
        // prior tick is already counted in otherConns). Only ever clamps a boost ABOVE the
        // default; the default/base path is untouched. Inert for the single active pool of the
        // uniform proof cell (one pool << ceiling) and byte-identical when both bump knobs are
        // off (targetConnLimit == poolConnectionLimit() then, so this block is skipped).
        if (targetConnLimit > impl.poolConnectionLimit())
        {
            const unsigned ceiling = impl.lossBoostedGlobalConnCeiling();
            unsigned otherConns = 0;
            for (const auto& p: mPools)
            {
                if (p && p.get() != pool && !p->mPinned)
                    otherConns += p->mNumberOfConnections;
            }
            const unsigned allowed = (ceiling > otherConns) ? (ceiling - otherConns) : 0u;
            const unsigned floorLimit = std::max<unsigned>(pool->mNumberOfConnections,
                                                           impl.poolConnectionLimit());
            const unsigned clamped =
                std::max<unsigned>(floorLimit, std::min<unsigned>(targetConnLimit, allowed));
            targetConnLimit = static_cast<unsigned char>(std::min<unsigned>(clamped, 255u));
        }

#ifndef NDEBUG
        pool->recordWsUploadStatsSampleLocked(impl);
#endif

        // [WsConnTelemetry] (SDK-5360 fu8 S8, Goal-0 gap #3): periodic per-pool conn-trajectory
        // line, OUTSIDE the gate branch so it emits on BOTH gate states -- the S7 GATE=0/K32
        // bench arm was unobservable (no [GoodputGate] lines and the 30-min guardrail kill
        // skipped the teardown stats), so its conn count was pure inference. Guarded to pools
        // with work so idle pools do not spam the trace; 0 = off.
        if (impl.mConnTelemetryMs &&
            (pool->mNumPoolFiles || pool->mNumChunksInFlight || pool->mUploadingFile) &&
            SteadyTime::difference(impl.currentTime, pool->mGateTelemetryNextDs) >= 0)
        {
            unsigned tOpen = 0;
            unsigned tBp = 0;
            pool->countOpenAndBackpressuredLocked(tOpen, tBp);
            LOG_debug << "[WsConnTelemetry] pool=" << static_cast<const void*>(pool)
                      << " files=" << pool->mNumPoolFiles
                      << " gate=" << (impl.mDatasetConnGate ? 1 : 0)
                      << " conns=" << static_cast<unsigned>(pool->mNumberOfConnections)
                      << " open=" << tOpen << " bp=" << tBp
                      << " inflight=" << pool->mNumChunksInFlight
                      << " resend=" << pool->mToResend.size()
                      << " confirmedBytes=" << pool->mConfirmedBytesTotal;
            pool->mGateTelemetryNextDs = impl.currentTime + impl.connTelemetryDs();
        }

        // Scale-up: goodput-saturation GATE v2 (SDK-5360 QCT-K) or the pre-gate unconditional
        // jump. targetConnLimit is the CEILING (base pool limit max'd with any active boost,
        // already global-ceiling-clamped above). Two regimes:
        //   * Gate OFF (MEGA_WS_DATASET_CONN_GATE=0) OR no boost and not above base: JUMP
        //     straight to targetConnLimit -- byte-identical to the pre-gate scale-up (the normal
        //     cold-start rise to the base default, and the unconditional dataset bump when the
        //     gate is off).
        //   * Gate ON AND (boost active OR the pool is parked ABOVE base): run the QCT-K
        //     controller. The above-base arm is the S8 FLAW-1 fix -- without it a pool at the
        //     ceiling (the bad-net steady state) or one whose boost lapsed was never revisited,
        //     so "then trim" was unreachable and extra conns stranded until pool retirement. The
        //     ceiling passed in is floored at the live count so a lapsed boost cannot present a
        //     degenerate ceiling below the current level. The pool is first brought to the base
        //     default un-ramped (the controller governs ONLY the region above the base; the base
        //     rise stays immediate).
        if (shouldScaleUp)
        {
            const bool boostActive = (targetConnLimit > impl.poolConnectionLimit());
            const bool aboveBase = (pool->mNumberOfConnections > impl.poolConnectionLimit());
            if (impl.mDatasetConnGate && (boostActive || aboveBase))
            {
                if (pool->mNumberOfConnections < impl.poolConnectionLimit())
                {
                    pool->setPoolNumConn(impl.poolConnectionLimit());
                }
                pool->runGoodputGateLocked(
                    impl,
                    std::max<unsigned char>(targetConnLimit, pool->mNumberOfConnections));
            }
            else if (pool->mNumberOfConnections < targetConnLimit)
            {
                pool->setPoolNumConn(targetConnLimit);
            }
        }

        if (pool->mNumberOfConnections > 1 && !shouldScaleUp &&
            SteadyTime::difference(impl.currentTime, pool->mLastActive) > POOLCONNKEEPALIVE)
        {
            pool->setPoolNumConn(1);
        }

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        // SDK-6775 seam: a test may age the pool past POOLFRESHNESS (same comparison).
        dstime poolFreshnessAgeDs =
            SteadyTime::difference(impl.currentTime, pool->mPoolCreationTime);
        DEBUG_TEST_HOOK_WS_POOL_FRESHNESS_AGE_DS(pool, poolFreshnessAgeDs);
        if (poolFreshnessAgeDs > POOLFRESHNESS)
#else
        if (SteadyTime::difference(impl.currentTime, pool->mPoolCreationTime) > POOLFRESHNESS)
#endif
            refreshPools();

        // S16 Lever C: a recent budget ASK counts as activity for the refresh decision (an
        // actively-asking pool is alive; refreshing it is churn). With the lever OFF,
        // mLastBudgetAskDs is never written (0) and this is byte-identical to the old
        // mLastActive-only condition. The POOLCONNKEEPALIVE trim above deliberately does NOT
        // get the max(): with the lever ON, a budget-starved pool's spare conns are true
        // traffic-idle and SHOULD trim to 1 (fewer stale conns to burn grants on).
        if ((pool->mUploadingFile || pool->mNumChunksInFlight || !pool->mToResend.empty()) &&
            SteadyTime::difference(impl.currentTime,
                                   std::max(pool->mLastActive, pool->mLastBudgetAskDs)) >
                SERVERTIMEOUT)
            refreshPools();

        // Ack-stall watchdog (SDK-5360 fu8 Session 6): force-reconnect a silently-hung OPEN
        // connection whose server acks have gone stale past ACKSTALLTIMEOUT while it still
        // holds in-flight chunks. Keys on the per-conn last-inbound-frame stamp (TRUE server
        // liveness), NOT pool->mLastActive — which our own chunk-prep sends bump, so a conn we
        // keep writing to but that never acks would otherwise stay undetected (the boss's
        // "stuck transfer" case: slow/lossy link, server silent, no TCP drop). Skips pinned and
        // retiring pools, and active server-throttle windows (the server is responsive then).
        // WsConn is worker-owned, so we SIGNAL via mForceReconnect (honoured beside the worker's
        // disconnectEpoch check) rather than closing here; the worker reuses closeWS -> onclose
        // -> retryChunksOnTheWireLocked so un-acked chunks are re-queued (acked bytes preserved
        // via mAckedIntervals). checkPools runs under uploadMutex, so pool->mConns is stable and
        // each conn's atomic stamp reads cleanly.
        // RETIRING pools are deliberately INCLUDED (fu8 S11): the stall freezes mLastActive, so
        // the SERVERTIMEOUT (20s) refresh fires before any window >= ~20s elapses and
        // applyRefreshedUrls retires the busy pool on a USC URL rotation; stillActive()'s
        // "grace via active files" then keeps the zombie alive forever, and a retiring-skip
        // here disarmed the watchdog in exactly the hung state it exists to recover (Jenkins
        // all-platform AckStall failures; local R1 repro: 4 refreshes in the 90s observe
        // window, forceReconnects=0 at the 45s default). Force-reconnect on a retiring pool is
        // safe: onclose re-queues the un-acked chunks, which gives the file pending bytes
        // again — precisely what lets it migrate off the retiring pool at the next dispatch.
        if (impl.mAckStallWatchdog && !pool->mPinned && !pool->throttledByServer())
        {
            dstime ackStallTimeout = impl.ackStallTimeoutDs();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
            DEBUG_TEST_HOOK_WSUPLOAD_ACKSTALL_TIMEOUT_DS(ackStallTimeout);
#endif
            // ENGINE-level inbound staleness gate (fu8 S11 F11; see the computation above the
            // pools loop). Zero engineNewestInboundDs (no OPEN conn anywhere ever received a
            // frame) counts as STALLED: replacement conns opened mid-stall keep 0 stamps and
            // must not disarm the gate (the per-conn fire conditions below still require the
            // conn's own stamps nonzero+stale, so a cold-start engine cannot fire off this
            // path).
            const bool engineInboundStalled =
                !engineNewestInboundDs ||
                SteadyTime::difference(impl.currentTime, engineNewestInboundDs) >
                    ackStallTimeout;
            for (WsConn* const conn: pool->mConns)
            {
                if (!engineInboundStalled)
                {
                    break;
                }
                if (!conn ||
                    conn->readyState.load(std::memory_order_relaxed) !=
                        WsConn::ReadyState::OPEN ||
                    conn->mChunksInFlight.empty())
                {
                    continue;
                }
                const dstime lastInbound =
                    conn->mLastInboundFrameDs.load(std::memory_order_relaxed);
                const dstime lastSend =
                    conn->mLastSendProgressDs.load(std::memory_order_relaxed);
                // A conn is HUNG only if BOTH server acks AND our own send progress have gone
                // silent past the window: no acks (server not responding) AND no bytes accepted
                // by curl_ws_send (send buffer wedged). A legitimately SLOW conn (rate-limited
                // via setmaxuploadspeed, low-bandwidth, or draining a pause) keeps stamping
                // lastSend and/or lastInbound, so it is NOT force-reconnected. This progress-guard
                // fixes the RepeatedPauseResumeMixedPools regression + the loss20 over-fire.
                if (lastInbound && lastSend &&
                    SteadyTime::difference(impl.currentTime, lastInbound) > ackStallTimeout &&
                    SteadyTime::difference(impl.currentTime, lastSend) > ackStallTimeout &&
                    !conn->mForceReconnect.load(std::memory_order_relaxed))
                {
                    LOG_warn << "[WsPoolMgr::checkPools] ack-stall: OPEN conn with "
                             << conn->mChunksInFlight.size()
                             << " in-flight chunk(s) but no server frame AND no send progress for "
                                "> ackStallTimeout ("
                             << ackStallTimeout << "ds); force-reconnecting [pool = " << pool
                             << "] [conn = " << conn << "]";
                    conn->mForceReconnect.store(true, std::memory_order_relaxed);
                    // notifyWorkersLocked() (NOT notifyWorkers()): checkPools already holds
                    // uploadMutex, and notifyWorkers() re-acquires it -> self-deadlock on the
                    // engine thread (froze the whole WS engine at the first watchdog fire).
                    impl.notifyWorkersLocked();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
                    DEBUG_TEST_HOOK_WS_ACKSTALL_FORCE_RECONNECT(conn, pool);
#endif
                }
            }
        }

        // S16 (R1 constraint): capped-mode FIRST-ACK stall — the accepted-write black-hole.
        // curl takes the whole chunk on a fresh conn (send stamp refreshed at acceptance),
        // then zero inbound forever (r5 win_9829: write at ds 89770, reaped only by the 45 s
        // watchdog at 90263 — one such event burns ~50 s of a 90 s capped window). The
        // idle-retire cannot touch it (in-flight non-empty) and the 45 s class above is
        // (a) too slow for the capped windows and (b) ENGINE-gated — on capped links,
        // sibling-pool acks keep the engine-wide stamp fresh (the r5 blindness), so the gate
        // never opens. This capped-only per-conn check bypasses the engine gate with a
        // shorter window. Misfire cost is one force-reconnect + requeue+refund (r4-proven
        // safe; no longer loss-branding after the S16 mLossObserved gate). The window must
        // cover a legitimate slow-wire chunk drain (default 25 s covers 1 MiB at >=42 KB/s;
        // env-sweepable). Uncapped: structurally unreachable.
        if (impl.mMaxUploadSpeed > 0 && impl.mAckStallWatchdog && !pool->mPinned &&
            !pool->throttledByServer())
        {
            const dstime firstAckWindow = impl.cappedFirstAckDs();
            for (WsConn* const conn: pool->mConns)
            {
                if (!conn ||
                    conn->readyState.load(std::memory_order_relaxed) !=
                        WsConn::ReadyState::OPEN ||
                    conn->mChunksInFlight.empty())
                {
                    continue;
                }
                const dstime lastInbound =
                    conn->mLastInboundFrameDs.load(std::memory_order_relaxed);
                const dstime lastSend =
                    conn->mLastSendProgressDs.load(std::memory_order_relaxed);
                if (lastInbound && lastSend &&
                    SteadyTime::difference(impl.currentTime, lastInbound) > firstAckWindow &&
                    SteadyTime::difference(impl.currentTime, lastSend) > firstAckWindow &&
                    !conn->mForceReconnect.load(std::memory_order_relaxed))
                {
                    LOG_warn << "[WsPoolMgr::checkPools] capped first-ack stall: OPEN conn "
                                "with "
                             << conn->mChunksInFlight.size()
                             << " in-flight chunk(s), no server frame AND no send progress "
                                "for > "
                             << firstAckWindow
                             << "ds under an app cap; force-reconnecting (accepted-write "
                                "black-hole class, S16 R1) [pool = "
                             << pool << "] [conn = " << conn << "]";
                    conn->mForceReconnect.store(true, std::memory_order_relaxed);
                    impl.notifyWorkersLocked();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
                    DEBUG_TEST_HOOK_WS_ACKSTALL_FORCE_RECONNECT(conn, pool);
#endif
                }
            }
        }

    }

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // SDK-6775 engine-side high-water marks (O(pools + connections), under uploadMutex).
    updateRestoreHwmLocked();
#endif

    // Tail-completion watchdog (SDK-5360 fu8 Session 9; reworked S11 to a PER-FILE clock).
    // Companion to the ack-stall guard for the state it structurally cannot see: a file whose
    // bytes are ALL server-confirmed but whose one-shot completion frame (upload token) was
    // lost — it then idles bytes-complete/completionless forever (S9 P6 evidence: 55-min
    // production wedge). The original per-pool clock (WsPool::mTailWedgeSinceDs) could never
    // accumulate a window >= the refresh cadence: the wedge freezes pool->mLastActive, so the
    // SERVERTIMEOUT (20s) refresh trigger fires first, applyRefreshedUrls marks the busy pool
    // retiring on any USC URL rotation (a pool with work cannot be retargeted), and the old
    // per-pool block skipped retiring pools — the watchdog disarmed itself in exactly the
    // state it exists to recover (Jenkins all-platform TailCompletionWatchdog failures; local
    // R2 repro: 13 refreshes across 360s, recoveries=0 at the 60s default window, while the
    // 5s test knob fired only because it beat the first refresh). The per-file clock survives
    // pool retirement and rebinding; a bound pool must merely be quiescent (no in-flight, no
    // resend, not server-throttled) for the wedge to accumulate. Recovery is unchanged: purge
    // + markFailedForRetry + onFail(API_EAGAIN, Retryable); the retry re-uploads the whole
    // file to a fresh server slot (Transfer::failed retires the old one, SDK-6795) and
    // fetches a completion there. Gated by mAckStallWatchdog so watchdog-off A/B arms
    // (MEGA_WS_ACKSTALL_WATCHDOG=0, e.g. the K32 comparability arm) stay byte-identical.
    // Runs under uploadMutex (checkPools contract). Two-phase (scan, then recover) because
    // the recovery path mutates engine bookkeeping while fileByNo is being iterated.
    // mTailCompletionWatchdog (default ON) narrows independently (fu8 S11 F6).
    if (impl.mAckStallWatchdog && impl.mTailCompletionWatchdog)
    {
        dstime tailTimeout = impl.tailCompletionTimeoutDs();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        DEBUG_TEST_HOOK_WSUPLOAD_TAILCOMPLETION_TIMEOUT_DS(tailTimeout);
#endif
        std::vector<WsUploadFile*> wedgedExpired;
        for (const auto& kv: impl.fileByNo)
        {
            WsUploadFile* const f = kv.second;
            if (!f)
            {
                continue;
            }
            WsPool* const fpool = f->mPool;
            const bool poolBusy = fpool && (fpool->mNumChunksInFlight != 0 ||
                                            !fpool->mToResend.empty() ||
                                            fpool->throttledByServer());
            if (f->paused() || poolBusy || !f->completionWedgeCandidateLocked())
            {
                f->mCompletionWedgeSinceDs = 0;
            }
            else if (!f->mCompletionWedgeSinceDs)
            {
                f->mCompletionWedgeSinceDs = impl.currentTime;
            }
            else if (SteadyTime::difference(impl.currentTime, f->mCompletionWedgeSinceDs) >
                     tailTimeout)
            {
                wedgedExpired.push_back(f);
            }
        }
        for (WsUploadFile* const wedged: wedgedExpired)
        {
            WsPool* const fpool = wedged->mPool;
            LOG_warn << "[WsPoolMgr::checkPools] tail-completion wedge: file "
                     << wedged->fileno() << " has all " << wedged->size()
                     << " bytes server-confirmed but no completion for > " << tailTimeout
                     << "ds; failing for retry [pool = " << fpool
                     << ((fpool && fpool->mRetiring) ? " (retiring)" : "") << "]";
            const std::uint32_t fileno = wedged->fileno();
            wedged->mCompletionWedgeSinceDs = 0;
            if (fpool)
            {
                fpool->purgeFileLocked(fileno);
                if (fpool->mUploadingFile == wedged)
                {
                    fpool->clearUploadingFileLocked();
                }
                fpool->mUFTQversion = impl.queueVersion.load(std::memory_order_relaxed);
            }
            wedged->markFailedForRetry(0);
            wedged->unsetPool();
            if (impl.mCb.onFail)
            {
                impl.mCb.onFail(wedged->transfer(),
                                API_EAGAIN,
                                0,
                                UploadEngine::FailureDisposition::Retryable);
            }
            impl.notifyWorkersLocked();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
            DEBUG_TEST_HOOK_WS_TAILCOMPLETION_RECOVERY(fileno, fpool);
#endif
        }
    }

    // Silent-byte-shortfall watchdog (SDK-6298 F-2). Third wedge class, sitting in the gap
    // between the ack-stall watchdog (needs in-flight work) and the tail-completion watchdog
    // (needs mBytesConfirmed >= mSize): an ack for a chunk whose in-flight entry was already
    // purged hits the "acked chunk not in-flight" early-return (ws_conn.cpp), so its byte credit
    // is lost BY DESIGN (the purged entry owned the ChunkFingerprintMacUpdate; crediting there
    // would corrupt MAC state). The file then sits with mHeadPos == size, mBytesConfirmed < size,
    // ZERO in-flight for it, ZERO resend for it, no completion — DEAD by construction: no
    // legitimate LIVE upload can hold this state for a full window (a live one keeps in-flight or
    // resend nonzero for the file, or still has bytes/EOF to send). So over-firing is safe here in
    // a way the F11 burst-churn concern (which was about firing on LIVE state) never was.
    // Recovery re-queues EXACTLY the un-acked gap chunks (collectUnackedGapChunks) — "rewind to
    // the lowest unconfirmed position and re-send", re-reading + re-encrypting. A chunk the server
    // ingests is credited and the file reaches bytes-complete (if the completion is still absent
    // the tail-completion watchdog above takes over). A chunk the server answers AlreadyOnServer
    // (opcode 2) is NOT credited (ws_conn.cpp: cancel only), so a shortfall made of opcode-2
    // chunks re-arms every window; its MAC re-ack is ignored by the merge if already folded.
    // Keyed on the SAME tail-completion window + override
    // (sibling class; the repro cell self-configures it per HR58) and gated identically
    // (mAckStallWatchdog — already && mLossRecovery — AND mTailCompletionWatchdog) so watchdog-off
    // A/B arms stay byte-identical. Per-file clock survives pool retirement. Two-phase (scan, then
    // recover) because the recovery mutates pool bookkeeping while fileByNo is iterated. Runs under
    // uploadMutex (checkPools contract). Candidate predicate is evaluated BEFORE the per-file
    // conn/resend scan so the O(conns·inflight) walk only runs for the rare finished-but-short
    // file.
    if (impl.mAckStallWatchdog && impl.mTailCompletionWatchdog)
    {
        dstime shortfallTimeout = impl.tailCompletionTimeoutDs();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        DEBUG_TEST_HOOK_WSUPLOAD_TAILCOMPLETION_TIMEOUT_DS(shortfallTimeout);
#endif
        std::vector<WsUploadFile*> shortfallExpired;
        for (const auto& kv: impl.fileByNo)
        {
            WsUploadFile* const f = kv.second;
            if (!f)
            {
                continue;
            }
            WsPool* const fpool = f->mPool;
            const bool candidate = fpool && !f->paused() && !fpool->throttledByServer() &&
                                   f->silentByteShortfallCandidateLocked();
            bool armed = false;
            if (candidate)
            {
                // Per-file in-flight/resend emptiness (unlike the pool-wide poolBusy the tail
                // watchdog uses, the shortfall wedge is per-file: a busy multi-file pool can still
                // strand THIS file). Only reached for a finished-but-short candidate, so the walk
                // is cold-path.
                const std::uint32_t fno = f->fileno();
                bool fileHasPoolWork = false;
                for (const WsChunk& rc: fpool->mToResend)
                {
                    if (rc.fileno == fno)
                    {
                        fileHasPoolWork = true;
                        break;
                    }
                }
                for (WsConn* const conn: fpool->mConns)
                {
                    if (fileHasPoolWork)
                        break;
                    if (!conn)
                        continue;
                    for (const auto& cf: conn->mChunksInFlight)
                    {
                        if (cf.first.fileno == fno)
                        {
                            fileHasPoolWork = true;
                            break;
                        }
                    }
                }
                armed = !fileHasPoolWork;
            }
            if (!armed)
            {
                f->mByteShortfallWedgeSinceDs = 0;
            }
            else if (!f->mByteShortfallWedgeSinceDs)
            {
                f->mByteShortfallWedgeSinceDs = impl.currentTime;
                LOG_warn << "[WsPoolMgr::checkPools] silent byte-shortfall wedge ARMED: file "
                         << f->fileno() << " confirmed=" << f->bytesConfirmed()
                         << " size=" << f->size() << " headPos=" << f->headPos()
                         << " (no in-flight/resend for this file, no completion) [pool = " << fpool
                         << ((fpool && fpool->mRetiring) ? " (retiring)" : "") << "]";
            }
            else if (SteadyTime::difference(impl.currentTime, f->mByteShortfallWedgeSinceDs) >
                     shortfallTimeout)
            {
                shortfallExpired.push_back(f);
            }
        }
        for (WsUploadFile* const wedged: shortfallExpired)
        {
            WsPool* const fpool = wedged->mPool;
            const std::uint32_t fileno = wedged->fileno();
            wedged->mByteShortfallWedgeSinceDs = 0;
            std::size_t requeued = 0;
            if (fpool && impl.mAckedChunkRewind)
            {
                requeued = wedged->collectUnackedGapChunks(fpool->mToResend);
            }
            LOG_warn << "[WsPoolMgr::checkPools] silent byte-shortfall wedge: file " << fileno
                     << " confirmed=" << wedged->bytesConfirmed() << " size=" << wedged->size()
                     << " headPos=" << wedged->headPos() << " re-queued " << requeued
                     << " gap chunk(s) for retry [pool = " << fpool
                     << ((fpool && fpool->mRetiring) ? " (retiring)" : "") << "]";
            if (requeued == 0)
            {
                // Nothing to mine from mAckedIntervals (MEGA_WS_ACKED_REWIND=0, or an
                // inconsistent set): fall back to the clean full restart (the whole file is
                // uploaded again to a fresh server slot, since Transfer::failed retires the old
                // one with its MACs, SDK-6795) so the wedge always clears — same recovery the
                // tail-completion watchdog uses.
                if (fpool)
                {
                    fpool->purgeFileLocked(fileno);
                    if (fpool->mUploadingFile == wedged)
                    {
                        fpool->clearUploadingFileLocked();
                    }
                    fpool->mUFTQversion = impl.queueVersion.load(std::memory_order_relaxed);
                }
                wedged->markFailedForRetry(0);
                wedged->unsetPool();
                if (impl.mCb.onFail)
                {
                    impl.mCb.onFail(wedged->transfer(),
                                    API_EAGAIN,
                                    0,
                                    UploadEngine::FailureDisposition::Retryable);
                }
            }
            impl.notifyWorkersLocked();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
            DEBUG_TEST_HOOK_WS_SILENT_BYTE_SHORTFALL_RECOVERY(fileno, fpool);
#endif
        }
    }

    // S13 round-3 (Cluster G): resend-stall watchdog — the blind spot BETWEEN the three
    // existing detectors. win_9642/win_9649 terminal telemetry showed bp=0 inflight=0
    // resend=1..2 with confirmedBytes frozen for 40-140 s and ZERO watchdog arms:
    // ack-stall needs in-flight work, tail/shortfall need the file's resend queue empty,
    // so a pool whose resend SERVE path is jammed (unpaused owners, no in-flight, no
    // server throttle, grants not flowing) is invisible to all of them by construction.
    // Linux cannot form the state (bare-host: acks beat force-closes so mToResend never
    // populates — trace-proven; poorRTT ×8: grants flow) — this detector is therefore
    // both the un-wedge AND the Windows evidence channel:
    //   stage 1 (reprime): dump the budget/waiter state (the RCA payload) and clear the
    //     budget-waiter queue — a stale head-of-line waiter blocks every grant by design
    //     of the strict-FIFO rule; entries re-register on their next ask, so clearing is
    //     free for a healthy pool. Wake the workers.
    //   stage 2 (full restart): if a second window expires still stalled, the proven
    //     tail-watchdog clean-restart for the stalled owners.
    // Window = the shortfall window scaled to fair low-cap physics: under a cap C the
    // front need N legitimately waits ~N/C per competitor grant (strict FIFO), so the
    // bound is max(window, 3*N*10ds/C) — a correct capped engine never arms.
    if (impl.mAckStallWatchdog && impl.mTailCompletionWatchdog)
    {
        const dstime stallBaseWindow = impl.tailCompletionTimeoutDs();
        for (const auto& pptr: mPools)
        {
            if (!pptr)
                continue;
            WsPool& pool = *pptr;
            if (pool.mNumChunksInFlight > 0 || pool.throttledByServer() || impl.paused)
            {
                pool.mResendStallSinceDs = 0;
                pool.mResendStallReprimed = false;
                continue;
            }
            // S15 round-1 (Cluster G): server-confirmed progress since arming disarms —
            // the pool is demonstrably alive (companion to the wire-accept reset in
            // sendChunk; pop-time resets are gone).
            if (pool.mResendStallSinceDs && pool.mLastConfirmAdvanceDs &&
                SteadyTime::difference(pool.mLastConfirmAdvanceDs, pool.mResendStallSinceDs) > 0)
            {
                pool.mResendStallSinceDs = 0;
                pool.mResendStallReprimed = false;
            }
            bool anyUnpausedOwner = false;
            m_off_t frontNeed = 0;
            for (const WsChunk& rc: pool.mToResend)
            {
                WsUploadFile* const owner = pool.findFile(rc.fileno, impl);
                if (owner && !owner->paused())
                {
                    anyUnpausedOwner = true;
                    if (!frontNeed)
                        frontNeed = static_cast<m_off_t>(rc.len);
                }
            }
            // S15 round-1 (Cluster G, fifth wedge class): a pool can be wedged with an
            // EMPTY resend queue (win_9741: pool E150 froze 42 s at resend=0,
            // inflight=0, confirms frozen — no detector had a hook on that state), and
            // the all-owners-paused park is only legitimate while no unpaused
            // pool-mate is starving behind it. Arm the same clocks when an unpaused
            // sendable file sits at zero in-flight with no confirm advance; frontNeed
            // scales the window to the fresh chunk the starving file would send next
            // (capped physics: a correct capped engine never lets this expire).
            bool unpausedSendableStarving = false;
            if (!anyUnpausedOwner)
            {
                for (const auto& kv: impl.fileByNo)
                {
                    WsUploadFile* const f = kv.second;
                    if (f && f->mPool == &pool && f->inPool() && !f->paused() &&
                        (f->headPos() < f->size() || !f->eofSet()))
                    {
                        unpausedSendableStarving = true;
                        if (!frontNeed && f->headPos() < f->size())
                            frontNeed =
                                static_cast<m_off_t>(chunkSizeAtPosition(f->headPos()));
                        break;
                    }
                }
            }
            if (!anyUnpausedOwner && !unpausedSendableStarving)
            {
                // Nothing unpaused wants to send: the legitimate parked/idle state.
                pool.mResendStallSinceDs = 0;
                pool.mResendStallReprimed = false;
                continue;
            }
            dstime window = stallBaseWindow;
            if (impl.mMaxUploadSpeed > 0 && frontNeed > 0)
            {
                const dstime accrualDs =
                    static_cast<dstime>((frontNeed * 10 * 3) / impl.mMaxUploadSpeed);
                window = std::max(window, accrualDs);
            }
            if (!pool.mResendStallSinceDs)
            {
                pool.mResendStallSinceDs = impl.currentTime;
                continue;
            }
            if (SteadyTime::difference(impl.currentTime, pool.mResendStallSinceDs) <= window)
            {
                continue;
            }
            // Expired. The state dump IS the RCA payload for the CI log.
            {
                std::string waiters;
                for (const auto& w: impl.mBudgetWaiters)
                {
                    waiters += " {key=";
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%p", w.key);
                    waiters += buf;
                    waiters += " bytes=" + std::to_string(w.bytes) +
                               " ageDs=" + std::to_string(
                                   SteadyTime::difference(impl.currentTime, w.lastAskDs)) + "}";
                }
                LOG_warn << "[WsPoolMgr::checkPools] RESEND-STALL "
                         << (pool.mResendStallReprimed ? "stage-2 (restart)" : "stage-1 (reprime)")
                         << ": pool=" << &pool << " resend=" << pool.mToResend.size()
                         << " mode=" << (anyUnpausedOwner ? "resend" : "frozen-progress")
                         << " frontNeed=" << frontNeed << " inflight=0 windowDs=" << window
                         << " lastConfirmAdvanceDs=" << pool.mLastConfirmAdvanceDs
                         << " budget=" << impl.mUploadBudget
                         << " maxSpeed=" << impl.mMaxUploadSpeed
                         << " waiters=" << impl.mBudgetWaiters.size() << waiters
                         << " (Cluster G, S13/S15)";
            }
            if (!pool.mResendStallReprimed)
            {
                impl.mBudgetWaiters.clear();
                pool.mResendStallReprimed = true;
                pool.mResendStallSinceDs = impl.currentTime;
                impl.notifyWorkersLocked();
                continue;
            }
            // Stage 2: clean full restart of the stalled unpaused owners (the proven
            // tail/shortfall recovery — rebuilds MAC state). NOTE (S15, P-S14-2): the
            // restart DISCARDS already-confirmed bytes and re-sends them
            // (ws_conn.cpp restart path does NOT re-credit — run 035 re-sent 11.5 MB
            // of confirmed data); acceptable as last-resort recovery, and the reason
            // the frozen-progress arm added in S15 deliberately reaches stage 1 only
            // in practice (its stalledOwners set is empty when the resend queue is).
            std::vector<std::uint32_t> stalledOwners;
            for (const WsChunk& rc: pool.mToResend)
            {
                WsUploadFile* const owner = pool.findFile(rc.fileno, impl);
                if (owner && !owner->paused() &&
                    std::find(stalledOwners.begin(), stalledOwners.end(), rc.fileno) ==
                        stalledOwners.end())
                {
                    stalledOwners.push_back(rc.fileno);
                }
            }
            for (const std::uint32_t fno: stalledOwners)
            {
                WsUploadFile* const owner = pool.findFile(fno, impl);
                if (!owner)
                    continue;
                LOG_warn << "[WsPoolMgr::checkPools] RESEND-STALL restarting file " << fno
                         << " confirmed=" << owner->bytesConfirmed() << " size=" << owner->size()
                         << " (Cluster G, S13)";
                pool.purgeFileLocked(fno);
                if (pool.mUploadingFile == owner)
                {
                    pool.clearUploadingFileLocked();
                }
                pool.mUFTQversion = impl.queueVersion.load(std::memory_order_relaxed);
                owner->markFailedForRetry(0);
                owner->unsetPool();
                if (impl.mCb.onFail)
                {
                    impl.mCb.onFail(owner->transfer(),
                                    API_EAGAIN,
                                    0,
                                    UploadEngine::FailureDisposition::Retryable);
                }
            }
            pool.mResendStallSinceDs = 0;
            pool.mResendStallReprimed = false;
            impl.notifyWorkersLocked();
        }
    }

    // throughput display tick (server-acked)
    for (auto* uf: mActiveFiles)
        uf->mClientActiveFilesTick = false;
    mActiveFiles.clear();
}

// refreshPools posts a series of lambdas to the client thread via wsPostToClientThread().
// Those lambdas capture `MegaClient&` by reference and rely on the SDK-wide contract that
// MegaClient destroys its UploadEngine synchronously on the client thread during teardown
// (~MegaClient), so every queued work item sees a live MegaClient. The `clearRefreshing`
// closure additionally re-validates wsEngine() identity under uploadMutex to guard against
// engine-replacement mid-flight (race scenario: an engine instance is replaced while a
// refresh-pools USC reply is in-flight).
void WsPoolMgr::refreshPools(const bool fromDistress)
{
    if (!mImpl)
        return;
    if (mImpl->stopping())
        return;

    const dstime now = SteadyTime::ds();

    // Distress/refresh-churn throttle (mDistressRefreshThrottle, MEGA_WS_REFRESH_THROTTLE).
    // Every refresh trigger (SERVERTIMEOUT periodic in checkPools, server event=5 Distress
    // in ws_conn.cpp, worker handshake-fail in ws_pool.cpp) funnels through here, so one
    // success-side minimum-spacing gate coalesces a storm of triggers into at most one
    // refresh per WS_REFRESH_MIN_INTERVAL. Correctness-neutral: a real URL change still
    // applies on the next admitted tick (<= interval later), and applyRefreshedUrls
    // preserves a still-valid URL by exact match, so a throttled-then-admitted refresh is
    // non-destructive when nothing changed. Liveness is preserved because a genuinely-dead
    // endpoint is independently backstopped by the handshake-failure escalation gate
    // (HANDSHAKEFAILTIMEOUT=60s in ws_pool.cpp), and WS_REFRESH_MIN_INTERVAL (30s) sits
    // strictly inside [SERVERTIMEOUT 20s, HANDSHAKEFAILTIMEOUT 60s] so the escalation path
    // is unaffected. On a clean link no trigger fires, so this gate never engages.
    if (mImpl->mDistressRefreshThrottle && mLastRefreshStartedDs &&
        SteadyTime::difference(now, mLastRefreshStartedDs) < WS_REFRESH_MIN_INTERVAL)
    {
        return;
    }

    if (now < mNextRefreshAttempt)
    {
        return;
    }

    if (mRefreshing.exchange(true))
    {
        return;
    }
    // Stamp at launch (not completion) so a slow USC round-trip cannot let a second
    // refresh slip in behind it. The fail-path exponential backoff (mNextRefreshAttempt)
    // still composes on top; whichever gate is longer wins.
    mLastRefreshStartedDs = now;
    if (fromDistress)
    {
        mPendingDistressClamp.store(true, std::memory_order_release);
    }
    // Count ADMITTED refreshes (past the throttle/backoff/latch gates), i.e. the ones that
    // actually launch a USC round-trip and can replace pools. This is the "refresh volume"
    // that W1/N4 correlated with peak RSS; surfaced per run so the bench can gate HR54 on
    // churn-free reps and quantify the churn->RSS relationship (ledger N7).
    ++mRefreshPoolsCount;

    const auto engineId = mImpl->instanceId();

    auto validateEngine = [](MegaClient& client, const std::uint64_t id) -> UploadEngine*
    {
        auto* engine = client.wsEngine();
        if (!engine || engine->instanceId() != id || engine->isStopping())
        {
            return nullptr;
        }
        return engine;
    };

    auto clearRefreshing = [](MegaClient& client, const std::uint64_t id)
    {
        if (auto* engine = client.wsEngine())
            engine->clearRefreshLatchForInstance(id);
    };

    mImpl->client.wsPostToClientThread(
        [engineId, validateEngine, clearRefreshing](MegaClient& client, TransferDbCommitter&)
        {
            if (!validateEngine(client, engineId))
            {
                clearRefreshing(client, engineId);
                return;
            }

            // Queue lockless USC command using the RequestDispatcher. This avoids blocking on
            // the main client-server channel when lockless channels are enabled.
            client.queueCommand(new CommandUSCForWsUpload(
                client,
                [&client, engineId, validateEngine, clearRefreshing](
                    Error e,
                    std::vector<std::pair<std::string, m_off_t>>&& sizeClasses)
                {
                    auto* currentEngine = validateEngine(client, engineId);
                    if (!currentEngine)
                    {
                        clearRefreshing(client, engineId);
                        return;
                    }

                    currentEngine->applyRefreshResultForInstance(engineId,
                                                                 e,
                                                                 std::move(sizeClasses));
                }));
        });
}

void WsPoolMgr::applyRefreshedUrls(std::vector<std::pair<std::string, m_off_t>> apiSizeClasses)
{
    if (apiSizeClasses.empty())
    {
        LOG_warn << "WsUpload: USC returned no upload pools";
        mPendingDistressClamp.store(false, std::memory_order_release);
        return;
    }

    const dstime now = SteadyTime::ds();

    // Mark all currently-active pools as retiring; we'll unretire those that still match.
    for (std::size_t i = 0; i < mPools.size(); ++i)
    {
        if (!mPools[i]->mPinned)
        {
            mPools[i]->mRetiring = true;
        }
    }

    for (std::size_t i = 0; i < apiSizeClasses.size(); ++i)
    {
        const auto& refreshed = apiSizeClasses[i];
        const auto activateMatchedPool = [this, i](const std::size_t matchedIndex)
        {
            if (matchedIndex != i)
            {
                std::swap(mPools[i], mPools[matchedIndex]);
            }
            mPools[i]->mRetiring = false;
        };

        bool matched = false;

        // Prefer exact endpoint identity to preserve in-flight state whenever possible.
        for (std::size_t j = mPools.size(); j-- > 0;)
        {
            if (mPools[j]->mPinned)
            {
                continue;
            }
            if (mPools[j]->mMaxFileSize == refreshed.second && mPools[j]->mUrl == refreshed.first)
            {
                mPools[j]->mPoolCreationTime = now;
                activateMatchedPool(j);
                matched = true;
                break;
            }
        }

        // Host+size fallback is only safe for a fully idle pool. Active pools keep retiring
        // and a new pool is created for the refreshed endpoint.
        if (!matched)
        {
            for (std::size_t j = mPools.size(); j-- > 0;)
            {
                WsPool* const pool = mPools[j].get();
                if (!pool || pool->mPinned || !pool->sameHostMaxSize(refreshed))
                {
                    continue;
                }

                const bool canRetarget =
                    poolHasNoWork(*pool) && pool->mConns.empty() &&
                    pool->mActiveThreads.empty() && pool->mExitingThreads.empty();
                if (!canRetarget)
                {
                    continue;
                }

                if (pool->mUrl != refreshed.first)
                {
                    LOG_info << "WsUpload: retargeting idle pool URL"
                             << " [old=" << pool->mUrl << "] [new=" << refreshed.first << "]";
                    pool->mUrl = refreshed.first;
                }

                pool->mPoolCreationTime = now;
                activateMatchedPool(j);
                matched = true;
                break;
            }
        }

        if (!matched)
        {
            mPools.insert(mPools.begin() + static_cast<std::ptrdiff_t>(i),
                          std::make_unique<WsPool>(refreshed,
                                                   i ? apiSizeClasses[i - 1].second : 0,
                                                   mImpl,
                                                   mImpl->poolConnectionLimit()));
        }
    }

    // SDK-5360 (Jenkins macos_9808): a pool left RETIRING while it still owns work keeps draining
    // its bound files (nextEligible reserves them, wsupload_engine.cpp nextEligible) but
    // shouldScaleUp excludes it from BOTH goodput-gate directions, and unlike markPoolRetiring the
    // direct mRetiring write above never lowers its conn level -- so the level the gate earned
    // above base stranded on the endpoint whose Distress asked us to leave it (10 conns / 27 s
    // observed). When the refresh was launched by that Distress, return such pools to base -- the
    // policy Impl::start() already applies to a retiring-with-work pool. Scoped to Distress on
    // purpose: refreshes driven by handshake failures under packet loss must keep the pool's
    // loss-boost while it drains. Not in the marking loop: a pool marked there may be un-retired by
    // an exact match.
    // followup2: the shed workers do NOT close immediately. drainShed=true stamps each of them
    // so it first drains its OWN connection (drain-before-exit in WsPool::poolWorkerThread)
    // instead of requeueing its in-flight chunks onto a dead socket and dropping any one-shot
    // opcode-4 completion frame it still owes -- the two ways the v1 clamp lost work under
    // packet loss. This is the ONLY call site that passes drainShed=true, so every other shed
    // path (gate retreat/trim, POOLCONNKEEPALIVE, stop()/start(), setMaxConnections, pinned
    // invalidation) keeps its pre-existing teardown exactly.
    if (mPendingDistressClamp.exchange(false, std::memory_order_acq_rel))
    {
        for (auto& p: mPools)
        {
            if (p && p->mRetiring && !poolHasNoWork(*p) &&
                p->mNumberOfConnections > mImpl->poolConnectionLimit())
            {
                LOG_info
                    << "WsUpload: distress refresh: clamping retiring-but-draining pool to base"
                    << " [url=" << p->mUrl
                    << "] [conns=" << static_cast<unsigned>(p->mNumberOfConnections) << " -> "
                    << static_cast<unsigned>(mImpl->poolConnectionLimit())
                    << "] [files=" << p->mNumPoolFiles << "] [inflight=" << p->mNumChunksInFlight
                    << "]";
                p->setPoolNumConn(mImpl->poolConnectionLimit(), /*drainShed=*/true);
            }
        }
    }
    bumpAllPools(now);
    LOG_info << "WsUpload: refreshed pools (" << apiSizeClasses.size() << " size classes)";
}

// Forwarding helper for ws_curl.cpp (and now any sibling TU). Defined here
// because UploadEngine::Impl is included in this TU via wsupload_engine.h.
unsigned char WsPoolMgr::pinnedPoolConnectionLimit() const
{
    return mImpl->poolConnectionLimit();
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
// ========== SDK-6775 test seams ==========

std::vector<m_off_t> WsPoolMgr::classBoundsForTestingLocked() const
{
    std::vector<std::pair<m_off_t, m_off_t>> ranges; // {min, max} of the live class pools
    for (const auto& p: mPools)
    {
        if (p && !p->mPinned && !p->mRetiring)
        {
            ranges.emplace_back(p->mMinFileSize, p->mMaxFileSize);
        }
    }
    std::sort(ranges.begin(), ranges.end());
    std::vector<m_off_t> bounds;
    bounds.reserve(ranges.size());
    for (const auto& r: ranges)
    {
        bounds.push_back(r.second);
    }
    return bounds;
}

int WsPoolMgr::classOfSizeForTesting(const std::vector<m_off_t>& bounds, const m_off_t size)
{
    for (std::size_t i = 0; i < bounds.size(); ++i)
    {
        if (!bounds[i] || size < bounds[i])
        {
            return static_cast<int>(i);
        }
    }
    return bounds.empty() ? -1 : static_cast<int>(bounds.size() - 1);
}

void WsPoolMgr::updateRestoreHwmLocked()
{
    const std::vector<m_off_t> bounds = classBoundsForTestingLocked();
    std::vector<unsigned> headsPerClass(bounds.size(), 0);
    std::vector<const std::string*> pinnedSendingUrls;
    std::vector<std::uint32_t> filesInFlight;
    unsigned pools = 0;
    unsigned classPools = 0;
    unsigned pinnedPools = 0;
    unsigned pinnedSending = 0;
    unsigned openClass = 0;
    unsigned openPinned = 0;
    unsigned poolsWithOpen = 0;
    unsigned retiringWithWork = 0;
    for (const auto& p: mPools)
    {
        if (!p)
        {
            continue;
        }
        ++pools;
        unsigned open = 0;
        for (const WsConn* const c: p->mConns)
        {
            if (!c)
            {
                continue;
            }
            if (c->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                ++open;
            }
            for (const auto& inFlight: c->mChunksInFlight)
            {
                if (std::find(filesInFlight.begin(), filesInFlight.end(), inFlight.first.fileno) ==
                    filesInFlight.end())
                {
                    filesInFlight.push_back(inFlight.first.fileno);
                }
            }
        }
        (p->mPinned ? pinnedPools : classPools) += 1;
        (p->mPinned ? openPinned : openClass) += open;
        poolsWithOpen += open ? 1 : 0;
        if (p->mUploadingFile && open)
        {
            const int cls = classOfSizeForTesting(bounds, p->mUploadingFile->size());
            if (cls >= 0)
            {
                ++headsPerClass[static_cast<std::size_t>(cls)];
            }
            if (p->mPinned)
            {
                ++pinnedSending;
                if (std::none_of(pinnedSendingUrls.begin(),
                                 pinnedSendingUrls.end(),
                                 [&p](const std::string* u)
                                 {
                                     return *u == p->mUrl;
                                 }))
                {
                    pinnedSendingUrls.push_back(&p->mUrl);
                }
            }
        }
        if (p->mRetiring && !poolHasNoWork(*p))
        {
            ++retiringWithWork;
        }
    }

    const auto raise = [](unsigned& mark, const std::size_t value)
    {
        if (value > mark)
        {
            mark = static_cast<unsigned>(value);
        }
    };
    raise(mHwm.hwmPools, pools);
    raise(mHwm.hwmClassPools, classPools);
    raise(mHwm.hwmPinnedPools, pinnedPools);
    raise(mHwm.hwmPinnedUrlsWithWork, pinnedSendingUrls.size());
    raise(mHwm.hwmPinnedSending, pinnedSending);
    raise(mHwm.hwmOpenConnsClass, openClass);
    raise(mHwm.hwmOpenConnsPinned, openPinned);
    raise(mHwm.hwmOpenConnsTotal, openClass + openPinned);
    raise(mHwm.hwmPoolsWithOpenConns, poolsWithOpen);
    raise(mHwm.hwmFilesWithBytesInFlight, filesInFlight.size());
    raise(mHwm.hwmRetiringPoolsWithWork, retiringWithWork);
    for (const unsigned heads: headsPerClass)
    {
        raise(mHwm.hwmHeadsPerClass, heads);
    }
    ++mHwm.passes;
}
#endif

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD
