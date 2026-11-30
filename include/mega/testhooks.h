/**
 * @file mega/testhooks.h
 * @brief helper classes for test cases to simulate various errors and special conditions
 *
 * (c) 2013-2017 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the the rules set forth in the Terms of Service.
 *
 * The MEGA SDK is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#ifndef MEGA_TESTHOOKS_H
#define MEGA_TESTHOOKS_H 1

#include "mega/transfer/ws/ws_quota_types.h"
#include "types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mega {

    // These hooks allow the sdk_test project to simulate some error / retry conditions, or cause smaller download block sizes for quicker tests
    // However they do require some (minimal) extra code in the SDK.
    // The preprocessor is used to ensure that code is not present for release builds, so it can't cause problems.
    // Additionally the hooks use std::function so a suitable compiler and library are needed to leverage those tests.

#ifndef NDEBUG
    #define MEGASDK_DEBUG_TEST_HOOKS_ENABLED
#endif

    // Forward declarations, enum, sub-struct, MegaTestHooks struct, and the
    // globalMegaTestHooks extern are ALWAYS compiled. Only the
    // DEBUG_TEST_HOOK_* macros below are gated on
    // MEGASDK_DEBUG_TEST_HOOKS_ENABLED — they expand to nothing in Release.
    // This keeps the struct ABI-stable across NDEBUG/non-NDEBUG, so test
    // code (and helpers like WsUploadDebugHelpers.h) can reference the
    // fields under both configurations; assignment in Release is a no-op
    // because the macro at the SDK call site emits zero instructions.

    struct MEGA_API HttpReq;
    class MEGA_API RaidBufferManager;
    class DebugTestHook;
    struct Transfer;
    class TransferDbCommitter;
    class chunkmac_map;

    namespace ws
    {
        struct WsConn;
        struct WsPool;
    } // namespace ws

    enum class WsUploadServerEventAction
    {
        None = 0,
        Drop = 1,
        Modify = 2,
    };

    struct WsUploadServerEventHook
    {
        WsUploadServerEventHook() = default;
        WsUploadServerEventHook(const WsUploadServerEventHook&) = delete;
        WsUploadServerEventHook& operator=(const WsUploadServerEventHook&) = delete;

        WsUploadServerEventHook(WsUploadServerEventHook&& other) noexcept
        {
            std::lock_guard<std::mutex> g(other.mMutex);
            sourceEvent = other.sourceEvent;
            targetEvent = other.targetEvent;
            targetChunkPos = other.targetChunkPos;
            action = other.action;
            fileno = other.fileno;
            maxHits = other.maxHits;
            hitCount = other.hitCount;
            secondaryDropEvent = other.secondaryDropEvent;
            secondaryDropHits = other.secondaryDropHits;
        }

        WsUploadServerEventHook& operator=(WsUploadServerEventHook&& other) noexcept
        {
            if (this == &other)
            {
                return *this;
            }

            std::scoped_lock lk(mMutex, other.mMutex);
            sourceEvent = other.sourceEvent;
            targetEvent = other.targetEvent;
            targetChunkPos = other.targetChunkPos;
            action = other.action;
            fileno = other.fileno;
            maxHits = other.maxHits;
            hitCount = other.hitCount;
            secondaryDropEvent = other.secondaryDropEvent;
            secondaryDropHits = other.secondaryDropHits;
            return *this;
        }

        void configure(WsUploadServerEventAction actionIn,
                       int sourceEventIn,
                       std::optional<int> targetEventIn = std::nullopt,
                       std::optional<std::uint32_t> filenoIn = std::nullopt,
                       std::optional<m_off_t> targetChunkPosIn = std::nullopt,
                       std::optional<int> maxHitsIn = std::nullopt)
        {
            std::lock_guard<std::mutex> g(mMutex);
            sourceEvent = sourceEventIn;
            targetEvent = targetEventIn;
            fileno = filenoIn;
            maxHits = maxHitsIn.value_or(1);
            targetChunkPos = targetChunkPosIn;
            action = actionIn;
            hitCount = 0;
        }

        // Secondary unconditional Drop rule: independent of the primary Modify/Drop
        // configure() above. Matches any inbound event whose id equals eventIdIn,
        // regardless of fileno or primary rule state. Used by B9 to suppress
        // out-of-band server event=5 Distress frames that would otherwise retire
        // the throttled pool mid-test.
        void configureSecondaryDrop(int eventIdIn)
        {
            std::lock_guard<std::mutex> g(mMutex);
            secondaryDropEvent = eventIdIn;
            secondaryDropHits = 0;
        }

        void reset()
        {
            std::lock_guard<std::mutex> g(mMutex);
            sourceEvent = 0;
            targetEvent.reset();
            targetChunkPos.reset();
            action = WsUploadServerEventAction::None;
            fileno.reset();
            maxHits = 1;
            hitCount = 0;
            secondaryDropEvent.reset();
            secondaryDropHits = 0;
        }

        int getHitCount() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return hitCount;
        }

        int getSecondaryDropHits() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return secondaryDropHits;
        }

        WsUploadServerEventAction evaluate(const std::uint32_t filenoIn,
                                           int& eventInOut,
                                           m_off_t& chunkPosInOut)
        {
            std::lock_guard<std::mutex> g(mMutex);

            // Secondary Drop rule runs first and is independent of the primary
            // action — needed so B9 can drop event=5 Distress while still
            // running a one-shot Modify on event=1.
            if (secondaryDropEvent.has_value() && *secondaryDropEvent == eventInOut)
            {
                ++secondaryDropHits;
                return WsUploadServerEventAction::Drop;
            }

            if (action == WsUploadServerEventAction::None || sourceEvent != eventInOut ||
                (fileno.has_value() && *fileno != filenoIn) ||
                (maxHits != 0 && hitCount >= maxHits))
            {
                return WsUploadServerEventAction::None;
            }

            ++hitCount;
            if (action == WsUploadServerEventAction::Modify)
            {
                if (targetEvent.has_value())
                {
                    eventInOut = *targetEvent;
                }
                if (targetChunkPos.has_value())
                {
                    chunkPosInOut = *targetChunkPos;
                }
            }
            return action;
        }

        // Fixture-level leak guard (SdkWsUploadTest::TearDown): true while any rule is armed.
        bool isArmed() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return action != WsUploadServerEventAction::None || secondaryDropEvent.has_value();
        }

    private:
        mutable std::mutex mMutex;
        WsUploadServerEventAction action = WsUploadServerEventAction::None;
        int sourceEvent = 0;
        std::optional<int> targetEvent;
        std::optional<m_off_t> targetChunkPos;
        std::optional<std::uint32_t> fileno;
        int maxHits = 1;
        int hitCount = 0;
        std::optional<int> secondaryDropEvent;
        int secondaryDropHits = 0;
    };

    // Fault-injection actions for WsBuf::sendWS (fix #6 deterministic repro).
    enum class WsSendFaultAction
    {
        None = 0,
        // Truncate the next curl_ws_send to a partial length so the SDK is left
        // mid-frame (mSendPos advanced but mSendPos < mDataLen, return false).
        ForcePartial = 1,
        // Tear the connection down (closeWS) while a frame is mid-flight, before
        // its continuation is presented on the same handle.
        ForceDrop = 2,
        // S16 stale-kill: emulate the Windows CI conn-death signature byte-exactly —
        // curl_ws_send fails (res=55 CURLE_SEND_ERROR, sent=0) on the first write to a
        // conn whose inbound stamp is older than the configured threshold. The call site
        // skips curl_ws_send and takes the identical error path (close-reason log +
        // closeWS), reproducing the stale-OPEN grant-burn deterministically on Linux.
        ForceError = 3,
    };

    // Self-locked, always-compiled fault hook (modeled on WsUploadServerEventHook).
    // Only the DEBUG_TEST_HOOK_WS_SEND_FAULT macro is gated on
    // MEGASDK_DEBUG_TEST_HOOKS_ENABLED. Drives the only deterministic mid-frame
    // trigger: ForcePartial leaves a half-sent frame, then ForceDrop closes the
    // socket between the partial curl_ws_send and its continuation (the existing
    // DEBUG_TEST_HOOK_WSCONN_FORCE_CLOSE_NOW fires only BETWEEN send passes, never
    // inside a partial frame). See fix #6 §6.3.
    struct WsSendFaultHook
    {
        WsSendFaultHook() = default;
        WsSendFaultHook(const WsSendFaultHook&) = delete;
        WsSendFaultHook& operator=(const WsSendFaultHook&) = delete;

        WsSendFaultHook(WsSendFaultHook&& other) noexcept
        {
            std::lock_guard<std::mutex> g(other.mMutex);
            mEnabled = other.mEnabled;
            mPartialBytes = other.mPartialBytes;
            mDropAfterPartial = other.mDropAfterPartial;
            mPartialHits = other.mPartialHits;
            mDropHits = other.mDropHits;
            mSawPartial = other.mSawPartial;
            mStaleKillEnabled = other.mStaleKillEnabled;
            mStaleKillThresholdDs = other.mStaleKillThresholdDs;
            mStaleKillMaxHits = other.mStaleKillMaxHits;
            mStaleKillHits = other.mStaleKillHits;
        }

        WsSendFaultHook& operator=(WsSendFaultHook&& other) noexcept
        {
            if (this == &other)
            {
                return *this;
            }
            std::scoped_lock lk(mMutex, other.mMutex);
            mEnabled = other.mEnabled;
            mPartialBytes = other.mPartialBytes;
            mDropAfterPartial = other.mDropAfterPartial;
            mPartialHits = other.mPartialHits;
            mDropHits = other.mDropHits;
            mSawPartial = other.mSawPartial;
            mStaleKillEnabled = other.mStaleKillEnabled;
            mStaleKillThresholdDs = other.mStaleKillThresholdDs;
            mStaleKillMaxHits = other.mStaleKillMaxHits;
            mStaleKillHits = other.mStaleKillHits;
            return *this;
        }

        // partialBytes: how many bytes curl_ws_send is allowed to take on the first
        // pass (must be >=1; the rest stays unsent so the SDK is mid-frame).
        // dropAfterPartial: if true, the pass immediately AFTER the forced partial
        // tears the connection down (closeWS) instead of continuing the frame.
        void configure(std::size_t partialBytes, bool dropAfterPartial)
        {
            std::lock_guard<std::mutex> g(mMutex);
            mEnabled = true;
            mPartialBytes = partialBytes ? partialBytes : 1;
            mDropAfterPartial = dropAfterPartial;
            mPartialHits = 0;
            mDropHits = 0;
            mSawPartial = false;
        }

        // S16 stale-kill mode: every send attempted on a conn whose inbound-idle age
        // exceeds idleThresholdDs fails exactly like the Windows CI kill (res=55, sent=0
        // — the call site skips curl_ws_send and takes the identical error path).
        // maxHits==0 means unbounded; independent of / composable with configure().
        void configureStaleKill(dstime idleThresholdDs, int maxHits)
        {
            std::lock_guard<std::mutex> g(mMutex);
            mStaleKillEnabled = true;
            mStaleKillThresholdDs = idleThresholdDs;
            mStaleKillMaxHits = maxHits;
            mStaleKillHits = 0;
        }

        void reset()
        {
            std::lock_guard<std::mutex> g(mMutex);
            mEnabled = false;
            mPartialBytes = 0;
            mDropAfterPartial = false;
            mPartialHits = 0;
            mDropHits = 0;
            mSawPartial = false;
            mStaleKillEnabled = false;
            mStaleKillThresholdDs = 0;
            mStaleKillMaxHits = 0;
            mStaleKillHits = 0;
        }

        int getPartialHits() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return mPartialHits;
        }

        int getDropHits() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return mDropHits;
        }

        int getStaleKillHits() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return mStaleKillHits;
        }

        // Called inside WsBuf::sendWS after `remaining` is computed and before
        // curl_ws_send. `remaining` is the full unsent length of the current frame;
        // idleInboundDs is the conn's inbound-idle age at this send attempt.
        // Returns the action; for ForcePartial sets forcedSendLen in [1, remaining-1].
        WsSendFaultAction evaluate(std::size_t remaining, dstime idleInboundDs,
                                   std::size_t& forcedSendLen)
        {
            std::lock_guard<std::mutex> g(mMutex);
            // Stale-kill precedes the partial/drop machinery: it emulates the transport
            // kill, which in production fires before any application-level fault.
            if (mStaleKillEnabled && remaining > 0 && idleInboundDs > mStaleKillThresholdDs &&
                (mStaleKillMaxHits == 0 || mStaleKillHits < mStaleKillMaxHits))
            {
                ++mStaleKillHits;
                return WsSendFaultAction::ForceError;
            }
            if (!mEnabled || remaining <= 1)
            {
                return WsSendFaultAction::None;
            }

            // Order matters: once a partial has been forced, the NEXT pass drops
            // (mid-frame), then the hook disarms itself (one partial + one drop).
            if (mSawPartial)
            {
                if (mDropAfterPartial)
                {
                    mSawPartial = false;
                    mEnabled = false;
                    ++mDropHits;
                    return WsSendFaultAction::ForceDrop;
                }
                return WsSendFaultAction::None;
            }

            std::size_t take = mPartialBytes;
            if (take >= remaining)
            {
                take = remaining - 1; // keep at least 1 byte unsent
            }
            if (take == 0)
            {
                return WsSendFaultAction::None;
            }
            forcedSendLen = take;
            mSawPartial = true;
            ++mPartialHits;
            return WsSendFaultAction::ForcePartial;
        }

    private:
        mutable std::mutex mMutex;
        bool mEnabled = false;
        std::size_t mPartialBytes = 0;
        bool mDropAfterPartial = false;
        int mPartialHits = 0;
        int mDropHits = 0;
        bool mSawPartial = false;
        // S16 stale-kill mode state (configureStaleKill / getStaleKillHits).
        bool mStaleKillEnabled = false;
        dstime mStaleKillThresholdDs = 0;
        int mStaleKillMaxHits = 0;
        int mStaleKillHits = 0;
    };

    // Budget-probe event kinds (SDK-5360 fu8 S16). Grant/Denial fire in
    // UploadEngine::Impl::consumeUploadBudget (keyed strict-FIFO path), Refund in
    // refundUploadBudget, Burn per requeued chunk in WsPool::retryChunksOnTheWireLocked —
    // a Burn is the wedge signature: a granted chunk that died on a stale conn and had to
    // be refunded + requeued.
    enum class WsBudgetProbeEvent
    {
        Grant = 0,
        Denial = 1,
        Refund = 2,
        Burn = 3,
    };

    // Self-locked, always-compiled budget-probe hook (SDK-5360 fu8 S16 Goal-1 validation:
    // no way existed to assert grant/refund/burn counts from a test). Counters only — every
    // call site runs UNDER the engine's uploadMutex, so this hook must never call back into
    // engine APIs or take other locks; its own mutex exists solely for cross-thread reads
    // from the test. Locked move ctor/assign like WsSendFaultHook above.
    struct WsBudgetProbeHook
    {
        struct Snapshot
        {
            std::uint64_t grants = 0;
            std::uint64_t denials = 0;
            std::uint64_t refunds = 0;
            std::uint64_t burns = 0;
            std::uint64_t grantBytes = 0;
            std::uint64_t refundBytes = 0;
        };

        WsBudgetProbeHook() = default;

        WsBudgetProbeHook(WsBudgetProbeHook&& other)
        {
            std::lock_guard<std::mutex> g(other.mMutex);
            mEnabled = other.mEnabled;
            mCounts = other.mCounts;
        }

        WsBudgetProbeHook& operator=(WsBudgetProbeHook&& other)
        {
            if (this != &other)
            {
                std::scoped_lock g(mMutex, other.mMutex);
                mEnabled = other.mEnabled;
                mCounts = other.mCounts;
            }
            return *this;
        }

        // Arm/disarm from the test. Disarmed (default) keeps the record() fast path to one
        // mutex-protected bool check; production builds never arm it.
        void setEnabled(bool enabled)
        {
            std::lock_guard<std::mutex> g(mMutex);
            mEnabled = enabled;
            if (enabled)
            {
                mCounts = Snapshot{};
            }
        }

        void record(WsBudgetProbeEvent event, std::uint64_t bytes)
        {
            std::lock_guard<std::mutex> g(mMutex);
            if (!mEnabled)
            {
                return;
            }
            switch (event)
            {
                case WsBudgetProbeEvent::Grant:
                    ++mCounts.grants;
                    mCounts.grantBytes += bytes;
                    break;
                case WsBudgetProbeEvent::Denial:
                    ++mCounts.denials;
                    break;
                case WsBudgetProbeEvent::Refund:
                    ++mCounts.refunds;
                    mCounts.refundBytes += bytes;
                    break;
                case WsBudgetProbeEvent::Burn:
                    ++mCounts.burns;
                    break;
            }
        }

        Snapshot snapshot() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return mCounts;
        }

    private:
        mutable std::mutex mMutex;
        bool mEnabled = false;
        Snapshot mCounts;
    };

    // SDK-6775: one WS connection event for onWsConnOpened / onWsConnClosed. conn and pool are
    // identity tokens (never dereferenced by a test); urlh is the first 8 hex digits of the URL's
    // SHA-256; localPort is the connection's local TCP port (CURLINFO_LOCAL_PORT, 0 if unknown),
    // which lets a test relay find the tunnel of this connection.
    struct WsConnEventForTesting
    {
        const void* conn = nullptr;
        const void* pool = nullptr;
        std::string url;
        std::string urlh;
        std::uint16_t localPort = 0;
        bool pinned = false;
    };

    // SDK-6775: URL-scoped WS send/recv seams. Self-locked (own mutex, locked move) like
    // WsRecvSwallowHook below. A test arms rules by pool URL:
    //  - SendCap (BH-U): after arming, curl_ws_send may accept `param` more bytes on each
    //    connection of the URL; then WsConn::curlSend returns without sending (no curl_ws_send,
    //    no send stamp). The baseline is taken once per (connection, arm generation) and kept
    //    until heal or re-arm, so a reconnect of the same WsConn does not refill it. connLimit > 0
    //    applies the rule to the first connLimit connections seen only (CONN1).
    //  - SendBlock (BLOCK-U): once per (connection, generation), the worker sleeps inside
    //    WsConn::curlSend for `param` ms (0 = until healed); a heal or the engine stopping ends it.
    //    Only a send that starts writing a frame blocks: a blocking send on a slow link blocks
    //    while it writes the whole frame in one call. A call with nothing to send, or one
    //    continuing a frame curl took in part, passes and leaves the block for the next frame.
    //    WsConn::curlSend checks every frame it starts, also the next buffer's frame it goes on
    //    to in the same call (after finishing a frame curl took in part).
    //  - RecvSwallow (SW-U): WsConn::curlRecv discards the inbound frames of the URL's connections.
    // healOnFire: the first ack-stall fire on a connection of the URL heals the rule; the test
    // reports fires with noteAckStallFire() from its onWsAckStallForceReconnect observer.
    // The product call sites read mArmedCount first (relaxed) and skip the lock when no rule is
    // armed. The product side runs on WS workers with uploadMutex released and never takes
    // uploadMutex while holding mMutex.
    struct WsUrlSeamHook
    {
        enum class Mode : std::uint8_t
        {
            SendCap,
            SendBlock,
            RecvSwallow,
        };

        struct Stats
        {
            std::uint64_t blockedSends = 0; // curlSend calls that returned without sending
            std::uint64_t blockWaits = 0; // SendBlock sleeps started
            std::uint64_t emptyPasses = 0; // SendBlock: sends starting no frame that passed
            std::uint64_t swallowed = 0; // inbound frames discarded
            unsigned connsSeen = 0; // distinct connections the rules applied to
            unsigned fires = 0; // ack-stall fires reported on the URL's connections
            bool armed = false; // some rule of the URL is armed (not healed)
        };

        WsUrlSeamHook() = default;
        WsUrlSeamHook(const WsUrlSeamHook&) = delete;
        WsUrlSeamHook& operator=(const WsUrlSeamHook&) = delete;

        WsUrlSeamHook(WsUrlSeamHook&& other) noexcept
        {
            std::lock_guard<std::mutex> g(other.mMutex);
            moveFromLocked(other);
        }

        WsUrlSeamHook& operator=(WsUrlSeamHook&& other) noexcept
        {
            if (this != &other)
            {
                std::scoped_lock lk(mMutex, other.mMutex);
                moveFromLocked(other);
            }
            return *this;
        }

        // Arms (or re-arms) the `mode` rule of `url`. Re-arming starts a new generation: fresh
        // per-connection baselines and stats.
        void arm(const std::string& url,
                 const Mode mode,
                 const std::uint64_t param = 0,
                 const unsigned connLimit = 0,
                 const bool healOnFire = false)
        {
            std::lock_guard<std::mutex> g(mMutex);
            Rule* r = findLocked(url, mode);
            if (!r)
            {
                mRules.push_back(Rule{});
                r = &mRules.back();
                r->url = url;
                r->mode = mode;
            }
            if (!r->armed)
            {
                mArmedCount.fetch_add(1, std::memory_order_relaxed);
            }
            r->armed = true;
            r->param = param;
            r->connLimit = connLimit;
            r->healOnFire = healOnFire;
            r->generation = ++mGeneration;
            r->conns.clear();
            r->stats = Stats{};
        }

        // Heals every rule of `url`: traffic flows again.
        void heal(const std::string& url)
        {
            std::lock_guard<std::mutex> g(mMutex);
            for (auto& r: mRules)
            {
                if (r.url == url)
                {
                    disarmLocked(r);
                }
            }
        }

        // An ack-stall fire on `conn`: counted for the URL the connection last reached a rule on;
        // the healOnFire rules of that URL are healed. Returns the URL (empty if none).
        std::string noteAckStallFire(const void* conn)
        {
            std::lock_guard<std::mutex> g(mMutex);
            std::string url;
            for (const auto& cu: mConnUrls)
            {
                if (cu.first == conn)
                {
                    url = cu.second;
                    break;
                }
            }
            for (auto& r: mRules)
            {
                if (url.empty() || r.url != url)
                {
                    continue;
                }
                ++r.stats.fires;
                if (r.healOnFire)
                {
                    disarmLocked(r);
                }
            }
            return url;
        }

        void reset()
        {
            std::lock_guard<std::mutex> g(mMutex);
            mRules.clear();
            mConnUrls.clear();
            mArmedCount.store(0, std::memory_order_relaxed);
        }

        Stats stats(const std::string& url) const
        {
            std::lock_guard<std::mutex> g(mMutex);
            Stats s;
            for (const auto& r: mRules)
            {
                if (r.url != url)
                {
                    continue;
                }
                s.blockedSends += r.stats.blockedSends;
                s.blockWaits += r.stats.blockWaits;
                s.emptyPasses += r.stats.emptyPasses;
                s.swallowed += r.stats.swallowed;
                s.connsSeen += r.stats.connsSeen;
                s.fires = r.stats.fires > s.fires ? r.stats.fires : s.fires;
                s.armed = s.armed || r.armed;
            }
            return s;
        }

        // Fast path for the product call sites.
        bool anyArmed() const noexcept
        {
            return mArmedCount.load(std::memory_order_relaxed) > 0;
        }

        // Product side, WsConn::curlSend: true = return without sending (SendCap reached).
        bool sendBlocked(const void* conn, const std::string& url, const std::uint64_t accepted)
        {
            std::lock_guard<std::mutex> g(mMutex);
            Rule* r = findLocked(url, Mode::SendCap);
            if (!r || !r->armed)
            {
                return false;
            }
            const ConnState* cs = connStateLocked(*r, conn, accepted);
            if (!cs || accepted < cs->baseline || accepted - cs->baseline < r->param)
            {
                return false;
            }
            ++r->stats.blockedSends;
            return true;
        }

        // Product side, WsConn::curlSend: the SendBlock sleep of a send that starts writing a frame
        // of frameBytes (0: the send starts no frame). stopRequested() is polled.
        template<class StopRequested>
        void sendBlockWait(const void* conn,
                           const std::string& url,
                           const long long frameBytes,
                           StopRequested&& stopRequested)
        {
            std::uint64_t ms = 0;
            std::uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> g(mMutex);
                Rule* r = findLocked(url, Mode::SendBlock);
                if (!r || !r->armed)
                {
                    return;
                }
                ConnState* cs = connStateLocked(*r, conn, 0);
                if (!cs || cs->blockDone)
                {
                    return;
                }
                if (frameBytes <= 0)
                {
                    ++r->stats.emptyPasses;
                    return;
                }
                cs->blockDone = true;
                ++r->stats.blockWaits;
                ms = r->param;
                generation = r->generation;
            }
            const auto start = std::chrono::steady_clock::now();
            while (!stopRequested())
            {
                {
                    std::lock_guard<std::mutex> g(mMutex);
                    const Rule* r = findLocked(url, Mode::SendBlock);
                    if (!r || !r->armed || r->generation != generation)
                    {
                        return;
                    }
                }
                if (ms && std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(ms))
                {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }

        // Product side, WsConn::curlRecv: true = discard this inbound frame.
        bool swallowRecv(const void* conn, const std::string& url)
        {
            std::lock_guard<std::mutex> g(mMutex);
            Rule* r = findLocked(url, Mode::RecvSwallow);
            if (!r || !r->armed || !connStateLocked(*r, conn, 0))
            {
                return false;
            }
            ++r->stats.swallowed;
            return true;
        }

    private:
        struct ConnState
        {
            const void* conn = nullptr;
            std::uint64_t baseline = 0;
            bool blockDone = false;
        };

        struct Rule
        {
            std::string url;
            Mode mode = Mode::SendCap;
            std::uint64_t param = 0;
            unsigned connLimit = 0;
            bool healOnFire = false;
            bool armed = false;
            std::uint64_t generation = 0;
            std::vector<ConnState> conns;
            Stats stats;
        };

        void moveFromLocked(WsUrlSeamHook& other)
        {
            mRules = std::move(other.mRules);
            mConnUrls = std::move(other.mConnUrls);
            mGeneration = other.mGeneration;
            mArmedCount.store(other.mArmedCount.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
            other.mRules.clear();
            other.mConnUrls.clear();
            other.mArmedCount.store(0, std::memory_order_relaxed);
        }

        Rule* findLocked(const std::string& url, const Mode mode)
        {
            for (auto& r: mRules)
            {
                if (r.mode == mode && r.url == url)
                {
                    return &r;
                }
            }
            return nullptr;
        }

        void disarmLocked(Rule& r)
        {
            if (r.armed)
            {
                r.armed = false;
                mArmedCount.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        // The rule's state for `conn`, created on first sight (baseline = accepted) unless the
        // rule's connLimit is already used up (nullptr: the rule does not apply to this conn).
        ConnState* connStateLocked(Rule& r, const void* conn, const std::uint64_t accepted)
        {
            for (auto& cs: r.conns)
            {
                if (cs.conn == conn)
                {
                    return &cs;
                }
            }
            if (r.connLimit && r.conns.size() >= r.connLimit)
            {
                return nullptr;
            }
            r.conns.push_back(ConnState{conn, accepted, false});
            ++r.stats.connsSeen;
            bool known = false;
            for (auto& cu: mConnUrls)
            {
                if (cu.first == conn)
                {
                    cu.second = r.url;
                    known = true;
                    break;
                }
            }
            if (!known)
            {
                mConnUrls.emplace_back(conn, r.url);
            }
            return &r.conns.back();
        }

        mutable std::mutex mMutex;
        std::vector<Rule> mRules;
        std::vector<std::pair<const void*, std::string>> mConnUrls; // last rule URL per conn
        std::uint64_t mGeneration = 0;
        std::atomic<int> mArmedCount{0};
    };

    // Self-locked, always-compiled recv-swallow hook (SDK-5360 fu8 Session 6 ack-stall
    // repro). When armed, WsConn::curlRecv DISCARDS inbound server frames without running
    // onmessage(), so the per-conn liveness stamp (WsConn::mLastInboundFrameDs) and the
    // pool-level mLastServerResponse are never refreshed: a silent-but-OPEN server (acks
    // stop while the socket stays OPEN and the SDK keeps sending). This is the only way to
    // exercise the ack-stall watchdog deterministically — WsUploadServerEventAction::Drop
    // fires AFTER the liveness stamp, so it cannot freeze liveness. Optionally let
    // `startAfterFrames` frames through first (so >=1 chunk is acked before the stall,
    // matching "uploaded partway then hung"). Only the DEBUG_TEST_HOOK_WS_RECV_SWALLOW macro
    // is gated on MEGASDK_DEBUG_TEST_HOOKS_ENABLED. Own internal mutex + locked move, like
    // WsSendFaultHook above.
    struct WsRecvSwallowHook
    {
        WsRecvSwallowHook() = default;
        WsRecvSwallowHook(const WsRecvSwallowHook&) = delete;
        WsRecvSwallowHook& operator=(const WsRecvSwallowHook&) = delete;

        WsRecvSwallowHook(WsRecvSwallowHook&& other) noexcept
        {
            std::lock_guard<std::mutex> g(other.mMutex);
            mEnabled = other.mEnabled;
            mStartAfterFrames = other.mStartAfterFrames;
            mSwallowDurationMs = other.mSwallowDurationMs;
            mFramesSeen = other.mFramesSeen;
            mSwallowed = other.mSwallowed;
            mSwallowStarted = other.mSwallowStarted;
            mSwallowStartTp = other.mSwallowStartTp;
        }

        WsRecvSwallowHook& operator=(WsRecvSwallowHook&& other) noexcept
        {
            if (this == &other)
            {
                return *this;
            }
            std::scoped_lock lk(mMutex, other.mMutex);
            mEnabled = other.mEnabled;
            mStartAfterFrames = other.mStartAfterFrames;
            mSwallowDurationMs = other.mSwallowDurationMs;
            mFramesSeen = other.mFramesSeen;
            mSwallowed = other.mSwallowed;
            mSwallowStarted = other.mSwallowStarted;
            mSwallowStartTp = other.mSwallowStartTp;
            return *this;
        }

        // startAfterFrames: inbound frames to let through before swallowing begins
        // (0 = swallow from the first frame).
        // swallowDurationMs: bounded swallow WINDOW (wall-clock ms, measured from the first
        // swallowed frame) after which swallowing STOPS and frames flow again — models a
        // TRANSIENT hang that then clears, so a watchdog-driven reconnect can recover the
        // upload (the transfer COMPLETES post-fix). 0 = swallow forever (permanent hang;
        // never recovers — use only for reconnect-attempt-counting tests, not completion).
        void configure(int startAfterFrames, int swallowDurationMs = 0)
        {
            std::lock_guard<std::mutex> g(mMutex);
            mEnabled = true;
            mStartAfterFrames = startAfterFrames < 0 ? 0 : startAfterFrames;
            mSwallowDurationMs = swallowDurationMs < 0 ? 0 : swallowDurationMs;
            mFramesSeen = 0;
            mSwallowed = 0;
            mSwallowStarted = false;
        }

        void reset()
        {
            std::lock_guard<std::mutex> g(mMutex);
            mEnabled = false;
            mStartAfterFrames = 0;
            mSwallowDurationMs = 0;
            mFramesSeen = 0;
            mSwallowed = 0;
            mSwallowStarted = false;
        }

        int getSwallowCount() const
        {
            std::lock_guard<std::mutex> g(mMutex);
            return mSwallowed;
        }

        // Called in WsConn::curlRecv just before onmessage(). Returns true to DISCARD the
        // frame (onmessage skipped). Swallowing begins after startAfterFrames frames and, if a
        // swallowDurationMs window was set, STOPS once that window elapses (frames flow again
        // so a reconnect can recover the upload); otherwise it continues until reset().
        bool shouldSwallow()
        {
            std::lock_guard<std::mutex> g(mMutex);
            if (!mEnabled)
            {
                return false;
            }
            if (mFramesSeen < mStartAfterFrames)
            {
                ++mFramesSeen;
                return false;
            }
            if (mSwallowDurationMs > 0)
            {
                const auto now = std::chrono::steady_clock::now();
                if (!mSwallowStarted)
                {
                    mSwallowStarted = true;
                    mSwallowStartTp = now;
                }
                const auto elapsedMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - mSwallowStartTp)
                        .count();
                if (elapsedMs >= mSwallowDurationMs)
                {
                    return false; // transient-hang window elapsed: let frames through again
                }
            }
            ++mSwallowed;
            return true;
        }

    private:
        mutable std::mutex mMutex;
        bool mEnabled = false;
        int mStartAfterFrames = 0;
        int mSwallowDurationMs = 0;
        int mFramesSeen = 0;
        int mSwallowed = 0;
        bool mSwallowStarted = false;
        std::chrono::steady_clock::time_point mSwallowStartTp;
    };

    // Action a test may impose on a "tfs" reply from onWsTfsResult (SDK-6298 quota
    // ledger). Apply = process normally; Drop = discard as if the reply were lost;
    // Requeue = re-post the application to a later exec cycle (stale-race determinism).
    // Always-compiled, like the WS enums above.
    enum class WsTfsReplyAction
    {
        Apply,
        Drop,
        Requeue,
    };

    // SDK-6515: the WS engine sites that use MegaClient after the engine's stop check, as reported
    // by onWsPastStopGateForTesting and onWsClientUseForTesting. Always-compiled, like the WS enums
    // above.
    enum class WsClientUseSite
    {
        FirstOpen, // WsUploadFile::readData, first open: mClient.fsaccess->newfileaccess()
        PeriodicStat, // WsUploadFile::readData, periodic stat: mClient.fsaccess->newfileaccess()
        InvalidatePinned, // UploadEngine::Impl::invalidatePinnedSessionUrl: wsPostToClientThread
        ReadFailureCallback, // WsPool::sendChunk after a failed read: impl.mCb.onFail
    };

    struct MegaTestHooks
    {
        // O-13: guards whole-struct assignment (e.g. `globalMegaTestHooks = MegaTestHooks();`
        // at SdkTest_test.cpp:7368 and scoped-destructor reset sites) against concurrent
        // worker-thread reads via DEBUG_TEST_HOOK_* macros. Every macro below uses the
        // copy-under-lock / invoke-outside-lock idiom so that callbacks may themselves
        // reset hooks without deadlocking. The move ctor/assign below acquire both mutexes
        // (source + destination) atomically with std::scoped_lock.
        mutable std::mutex mMutex;

        MegaTestHooks() = default;

        MegaTestHooks(const MegaTestHooks&) = delete;
        MegaTestHooks& operator=(const MegaTestHooks&) = delete;

        MegaTestHooks(MegaTestHooks&& other) noexcept
        {
            std::scoped_lock g(other.mMutex);
            moveFieldsFrom(std::move(other));
        }

        MegaTestHooks& operator=(MegaTestHooks&& other) noexcept
        {
            if (this == &other)
                return *this;
            std::scoped_lock g(mMutex, other.mMutex);
            moveFieldsFrom(std::move(other));
            return *this;
        }

        std::function<bool(HttpReq*)> onHttpReqPost;
        std::function<void(RaidBufferManager*)> onSetIsRaid;
        std::function<void(error e)> onUploadChunkFailed;
        std::function<void(const m_off_t)> onProgressCompletedUpdate;
        std::function<void(const m_off_t)> onProgressContiguousUpdate;
        std::function<bool(Transfer*, TransferDbCommitter&)> onUploadChunkSucceeded;
        std::function<void(const double, const m_off_t, const m_off_t)> onTransferReportProgress;
        std::function<void(error e)> onDownloadFailed;
        // interceptSCRequest / interceptSCChunk: read-only from the client thread.
        // - globalMegaTestHooks.interceptSCRequest is read inside MegaClient::chooseScParsingMode()
        //   (src/megaclient.cpp:26446) which runs on the client thread.
        // - megaTestHooks.interceptSCChunk is a per-client member read inside
        //   MegaClient::handleScInStreaming() (src/megaclient.cpp:26722), also client thread.
        // No worker-thread reader exists, so these two fields intentionally have no
        // DEBUG_TEST_HOOK_* macro and are read without taking mMutex. The outer
        // move ctor/op= still include them so that `globalMegaTestHooks = MegaTestHooks();`
        // resets them atomically w.r.t. any future worker-thread reader that might be
        // introduced.
        std::function<void(std::unique_ptr<HttpReq>&)> interceptSCRequest;
        std::function<void(std::unique_ptr<HttpReq>&)> interceptSCChunk;
        // Per-client, read on the client thread before a successful sc50 (user alerts) response
        // is parsed. It can change the response body.
        std::function<void(std::string&)> interceptSCUserAlertsResponse;
        // Called when an HTTP 1xx (e.g. the 103 heartbeat) is received, with the status code and
        // the receiving request's id. Used to observe server heartbeats from tests (the id lets a
        // test tell heartbeats on one request from another).
        std::function<void(int /*statusCode*/, uint32_t /*reqId*/)> onHeartbeatReceived;
        std::function<void(m_off_t&)> onLimitMaxReqSize;
        std::function<void(int&, unsigned)> onHookNumberOfConnections;
        std::function<void(bool&)> onHookDownloadRequestSingleUrl;
        std::function<void(m_time_t&)> onHookResetTransferLastAccessTime;
        std::function<void(std::unique_ptr<HttpReq>&)> interceptLocklessCSRequest;
        std::function<void(HttpReq*)> interceptCSRequest;
        std::function<
            void(const int /*httpStatus*/, const unsigned /*curlCode*/, const bool /*failed*/)>
            onHttpReqFinish;
        // SDK-6515 ordering seam: fired from ~CurlHttpIO right after the curl_global_cleanup()
        // decision and OUTSIDE curlMutex. remainingInstances is the post-decrement count of live
        // CurlHttpIO objects; performed says whether curl_global_cleanup() actually ran — false
        // when it was skipped because a WS upload engine had been leaked at locallogout (see
        // CurlHttpIO::keepGlobalStateAlive). Observation only.
        std::function<void(int /*remainingInstances*/, bool /*performed*/)> onCurlGlobalCleanup;
        // SDK-6515 send-boundary seam: fired twice around the single curl_ws_send() in
        // WsBuf::sendWS, on the pool worker thread, with the upload mutex released (ScopedUnlock
        // in WsPool::poolWorkerThread). afterSend=false fires BEFORE the call (res is 0) and may
        // block: a parked worker is in the same engine state as one blocked inside a Windows
        // Schannel send (live easy handle, no stop check). afterSend=true reports the CURLcode.
        // conn is the WsConn, for identity only.
        std::function<void(const void* /*conn*/, bool /*afterSend*/, int /*res*/)>
            onWsSendBoundaryForTesting;
        std::function<bool(const std::string&, long, std::string&)> onWsHandshake;
        std::function<void(dstime&)> onWsUploadSustainedHandshakeFailureWindowDs;
        // C-7 (SDK-5360 fu8 S12): consulted at the sustained-handshake-failure escalation
        // gate's candidate-resolution site (WsPool::poolWorkerThread). Receives the pool and
        // the resolved candidate's fileno (0 when the gate found no candidate naturally);
        // returning true VETOES the candidate — observationally identical to the real
        // mid-migration null — so a test can flap eligibility phase-locked to gate
        // evaluations. Fires on every satisfied-gate evaluation, so it doubles as the
        // evaluation-cycle marker.
        std::function<bool(ws::WsPool* /*pool*/, std::uint32_t /*candidateFileno*/)>
            onWsHandshakeFailureCandidateVeto;
        // S12 Cluster-E repro seam: invoked from WsUploadFile::readData on the
        // first-open path, with the engine mutex RELEASED and ActiveIOGuard held —
        // exactly the state of a reader blocked in a filesystem syscall. The test's
        // lambda sleeps to simulate the stuck read; the locallogout path must stay
        // bounded regardless.
        std::function<void(std::uint32_t /*fileno*/)> onWsUploadBlockingReadForTesting;
        // SDK-6515 seams around each WsClientUseSite, on the worker thread. id is the upload's
        // fileno (for InvalidatePinned, the first victim's). onWsPastStopGateForTesting fires once
        // the site has passed the engine's stop check, with the upload mutex released, and may
        // block: a parked worker is in the state of one descheduled there. onWsClientUseForTesting
        // fires immediately before the MegaClient use; returning true makes the site take its
        // existing stop-bail return instead, so a test can record a use after the engine leaked
        // without executing it.
        std::function<void(WsClientUseSite /*site*/, std::uint32_t /*id*/)>
            onWsPastStopGateForTesting;
        std::function<bool(WsClientUseSite /*site*/, std::uint32_t /*id*/)> onWsClientUseForTesting;
        // S16 Gate-3 seam: fired from WsUploadFile::queueConfirmedChunkMacs whenever a
        // server-confirmed chunkmac map is queued (worker thread, pre-drain) — the
        // deterministic mid-transfer statecache exercise keys its commit+logout on it.
        std::function<void(std::uint32_t /*fileno*/, std::size_t /*queuedMaps*/)>
            onWsConfirmedMacsQueuedForTesting;
        std::function<void(const char* /*reason*/, bool /*stillTracked*/)>
            onWsUploadFailureDetached;
        std::function<bool(std::uint32_t /*fileno*/, std::string& /*payload*/)>
            onWsUploadCorruptToken;
        // SDK-6795 integrity tests: fault injection at the upload token (WS and HTTP), after the
        // chunk MACs are merged and before the node key is built. A test can drop chunk MACs
        // here (chunkmac_map::dropChunkMacForTesting) to make the gaps an incomplete merge would.
        std::function<void(m_off_t /*fileSize*/, chunkmac_map& /*macs*/)> onUploadTokenChunkMacs;
        // SDK-6820 tests: the WS client-thread merge (MegaClient::wsMergeDrainedChunkMacs) ignored
        // this many re-sent chunk MACs at or below the condensed prefix. Lets a test prove that a
        // below-fold re-ack reached the merge. Client thread.
        std::function<void(size_t /*ignored*/)> onWsMergeIgnoredFoldedChunkMacs;
        // SDK-6795 integrity tests: an upload that holds its token and waits to create the node
        // (TransferSlot::doio), before any check. Lets a test emulate a transfer cached by an
        // older SDK.
        std::function<void(Transfer& /*transfer*/)> onPendingUploadCompletion;
        std::function<void(int /*tag*/)> onUploadPutnodesStarted;
        std::function<void(MegaClient* /*client*/, std::uint64_t /*apType nameid*/)>
            onActionPacketProcessed;
        // B9 regression hooks. Read/written only from the pool worker thread + test
        // thread; assignment to either field must go through globalMegaTestHooks like
        // every other hook. Returning true from onWsConnForceCloseNow requests that the
        // caller transition the WsConn to CLOSED before the next loop iteration.
        std::function<bool(ws::WsConn* /*conn*/,
                           ws::WsPool* /*pool*/,
                           const std::string& /*poolUrl*/)>
            onWsConnForceCloseNow;
        std::function<void(ws::WsPool* /*pool*/,
                           unsigned /*retryCount*/,
                           dstime /*firstFailureDs*/)>
            onWsPoolReconnectAttempt;
        // Fires when the ack-stall watchdog (WsPoolMgr::checkPools) force-reconnects a
        // silently-hung OPEN connection (SDK-5360 fu8 S6). Lets a test count watchdog firings
        // UNAMBIGUOUSLY (distinct from onWsPoolReconnectAttempt, which also fires on
        // cold-start handshakes). Read-only from the WS engine thread under uploadMutex.
        std::function<void(ws::WsConn* /*conn*/, ws::WsPool* /*pool*/)>
            onWsAckStallForceReconnect;
        // Fires when the tail-completion watchdog (SDK-5360 fu8 S9) fails a bytes-complete-
        // but-completionless file for retry (WsPoolMgr::checkPools). Lets a test observe the
        // recovery deterministically. Fires on the WS engine thread under uploadMutex.
        std::function<void(std::uint32_t /*fileno*/, ws::WsPool* /*pool*/)>
            onWsTailCompletionRecovery;
        // Returns true to DROP an upload-completion frame for this fileno (one-shot frame-loss
        // simulation for the fu8 S9 tail-completion watchdog test): recordUploadCompleted/
        // uploadCompleted/onComplete are all skipped, leaving the file bytes-confirmed but
        // completionless — the exact wedge the watchdog recovers. WS engine thread.
        std::function<bool(std::uint32_t /*fileno*/)> onWsUploadDropCompletion;
        // Fires when the silent-byte-shortfall watchdog (SDK-6298 F-2, WsPoolMgr::checkPools)
        // re-drives a file whose server-confirmed byte COUNT froze below size with nothing in
        // flight and nothing to resend — the orphan-ack purge wedge that sits between the
        // ack-stall watchdog (needs in-flight work) and the tail-completion watchdog (needs
        // bytesConfirmed >= size). A DEDICATED observer (distinct from onWsAckStallForceReconnect
        // and onWsTailCompletionRecovery) so a test can attribute the recovery to THIS detector.
        // Fires on the WS engine thread under uploadMutex.
        std::function<void(std::uint32_t /*fileno*/, ws::WsPool* /*pool*/)>
            onWsSilentByteShortfallRecovery;
        // Deterministic F-2 repro: consulted per in-flight chunk in WsPoolMgr::checkPools;
        // returning true removes THAT in-flight entry (the first the hook accepts) without
        // crediting or re-queuing it, simulating the mChunksInFlight bookkeeping race that
        // strands one chunk's server-ack as an orphan and freezes confirmedBytes one chunk
        // short. WS engine thread under uploadMutex.
        std::function<bool(std::uint32_t /*fileno*/)> onWsPurgeInflightForTesting;
        // Fires when Transfer::ws_session_url is rewritten by client-thread bookkeeping
        // (onStart re-population or invalidatePinnedSessionUrl clearing). Used by the
        // InvalidPinned test to deterministically observe WS pool transitions instead
        // of polling. Fires on the client thread, after any engine mutex release.
        std::function<void(int /*transferTag*/,
                           const std::string& /*oldUrl*/,
                           const std::string& /*newUrl*/,
                           const char* /*reason*/)>
            onWsSessionUrlTransition;
        // Fires inside WsPool::sendChunk just before a chunk is enqueued in mChunksInFlight
        // and written to the wire. Returning true requests that the chunk-send be
        // short-circuited and the transfer driven through its OVERQUOTA failure path
        // (mCb.onFail(t, API_EOVERQUOTA, 0, Retryable) → Transfer::failed(API_EOVERQUOTA)
        // → activateoverquota(0, false) → app->transfer_failed(t, API_EOVERQUOTA, 0)).
        // Hook receives the transfer's tag so tests can inject on a specific transfer.
        // Used by SdkWsUploadTest.OverquotaDuringTransfer to deterministically exercise
        // the WS-channel OVERQUOTA path without depending on staging quota state.
        std::function<bool(int /*transferTag*/)> onWsChunkSendOverquota;
        // SDK-6600 wire observer: fires in WsPool::sendChunk right before a frame is handed to
        // WsConn::sendChunkData, i.e. once per frame put on the wire (fresh chunks, resent
        // chunks and the zero-length EOF frame alike). Carries the pool URL the connection is
        // bound to, the frame's fileno/pos/len and the owning file's local path, which (unlike
        // the transfer tag) is stable across sessions. Fires on a WS worker thread with the
        // engine uploadMutex held: the callback must only record, never call engine APIs.
        std::function<void(const std::string& /*url*/,
                           std::uint32_t /*fileno*/,
                           m_off_t /*pos*/,
                           int /*len*/,
                           const std::string& /*localPath*/)>
            onWsChunkSent;
        // S15 FIX-T regression seam: fired once from wsLocallogoutCleanup after the
        // worker quiesce window with the engine's count of worker-loop iterations
        // executed while stopping() was already true. Post-fix invariant: <=1 per
        // worker lifetime (the loop condition exits before re-entry). If the
        // `!stopping()` loop-exit condition ever regresses, parked workers hot-loop
        // and this count explodes (hundreds within one teardown) on every platform —
        // deterministically, no starvation timing needed. Asserted (<=64) by
        // SdkWsUploadTest.LocallogoutBoundedWithStuckReadIO.
        std::function<void(std::uint64_t /*itersWhileStopping*/)> onWsTeardownWorkerChurn;
        // SDK-6476 seam: fired once from wsLocallogoutCleanup right after the bounded worker
        // quiesce wait, BEFORE the branch it reports on: quiesced==true means every engine
        // thread exited and the engine is destroyed normally; quiesced==false means the
        // bounded containment path is taken and the engine is intentionally leaked.
        // liveWorkers is the pool-worker count still alive at that moment and elapsedMs the
        // locallogout phase time. Lets tests assert WHICH branch ran without scraping logs
        // (LocallogoutCancelsBlackholedHandshake expects true, LocallogoutBoundedWithStuckReadIO
        // expects false).
        std::function<void(bool /*quiesced*/, int /*liveWorkers*/, std::int64_t /*elapsedMs*/)>
            onWsEngineQuiesceOutcome;
        // Goodput-saturation gate v2 (SDK-5360 QCT-K) controller-input seams. Both fire on the
        // WS engine thread under uploadMutex, inside WsPool::runGoodputGateLocked, so a test can
        // drive the ramp controller with a deterministic synthetic signal while the REAL send
        // path keeps flowing (the hooks override only the controller's VIEW, not the wire):
        //  - onWsGateBackpressureSample: per-tick backpressure sampler (step A). `open` is the
        //    live OPEN-conn count; the test writes `bp` (the backpressured count) to forge a
        //    quorum (e.g. bp=open => 100 %) independent of worker send-buffer timing.
        //  - onWsGateGoodputSample: goodput judge (window baseline + probe horizon). The test
        //    writes `bps` from a synthetic conns->goodput curve to prove the gain-judged stop
        //    below the ceiling and the knee retreat without depending on real link behaviour.
        // `pool` is an opaque WsPool identity token (const void*), matching the controller's
        // HR23 discipline — the hooks never dereference pool state, so no full type is needed.
        std::function<void(const void* /*pool*/, unsigned /*open*/, unsigned& /*bp*/)>
            onWsGateBackpressureSample;
        std::function<void(const void* /*pool*/, unsigned /*conns*/, double& /*bps*/)>
            onWsGateGoodputSample;
        // WsUploadServerEventHook has its own internal mutex and its own locked move
        // ctor/op=; the outer mMutex keeps the enclosing struct move atomic, and the
        // sub-object's mutex keeps its fields safe for evaluate() from any thread.
        WsUploadServerEventHook wsUploadServerEventHook;
        // Self-locked WS send-fault hook (fix #6 deterministic repro); own internal
        // mutex + locked move, like wsUploadServerEventHook above.
        WsSendFaultHook wsSendFaultHook;
        // Self-locked (own internal mutex + locked move), always compiled — see
        // WsBudgetProbeHook above (SDK-5360 fu8 S16).
        WsBudgetProbeHook wsBudgetProbeHook;
        // Self-locked WS recv-swallow hook (fu8 S6 ack-stall repro); own internal mutex +
        // locked move, like wsSendFaultHook above.
        WsRecvSwallowHook wsRecvSwallowHook;
        // Allows tests to override completion payload length observed by WS upload handling.
        std::function<void(int&)> onWsUploadCompletionPayloadLen;
        // Allow tests to override the ack-stall / tail-completion watchdog windows at their
        // checkPools read sites (HR58: tests must pass with NO env; the env knobs are
        // read-once statics seeded at engine construction, which happens at login — before a
        // test body can install hooks — so a runtime seam is required for self-configuration).
        std::function<void(dstime&)> onWsUploadAckStallTimeoutDs;
        std::function<void(dstime&)> onWsUploadTailCompletionTimeoutDs;
        // SDK-6860: true makes this WS upload's post-upload verify report a transient error, so it
        // stays in the transfer list after it left the WS queue, until the verify retry.
        std::function<bool(int /*tag*/)> onWsUploadVerifyHold;
        // SDK-6775 seams (restored uploads, pinned pools). The observers only record.
        // onWsConnOpened / onWsConnClosed fire on the connection's WS worker and
        // onWsPinnedInvalidated after the invalidation, all with uploadMutex RELEASED;
        // onWsAdmissionReleased fires UNDER uploadMutex and must never call the engine.
        std::function<void(const WsConnEventForTesting&)> onWsConnOpened;
        std::function<void(const WsConnEventForTesting&, const char* /*reason*/)> onWsConnClosed;
        std::function<void(const std::string& /*urlh*/, const char* /*reason*/)>
            onWsPinnedInvalidated;
        std::function<void(const std::string& /*urlh*/, const char* /*reason*/)>
            onWsAdmissionReleased;
        // USC-B: rewrites the size classes of a successful USC reply before they are applied
        // (client thread, under uploadMutex); drop = true turns the reply into an API_EAGAIN
        // failure.
        std::function<void(std::vector<std::pair<std::string, m_off_t>>& /*urls*/, bool& /*drop*/)>
            onWsUscSizeClasses;
        // A pool's age at the POOLFRESHNESS check (WS manager, under uploadMutex): a test can age
        // a pool past 24 h. pool is an identity token.
        std::function<void(const void* /*pool*/, dstime& /*ageDs*/)> onWsPoolFreshnessAgeDs;
        // A pinned URL's age since its last use, at the admission age guard (WS manager, under
        // uploadMutex).
        std::function<void(const std::string& /*url*/, m_time_t& /*ageS*/)> onWsPinnedUrlAgeS;
        // SDK-6775: a pinned connection's worker inside the read that precedes acting on a
        // force-reconnect (worker, uploadMutex released). conn is an identity token.
        std::function<void(const void* /*conn*/, const std::string& /*url*/)> onWsHonourRead;
        // SDK-6775: the WS manager inside its unlocked curl poll (manager thread, uploadMutex
        // released). A test may sleep here to stand for a process freeze.
        std::function<void()> onWsManagerPoll;
        // SDK-6775: the turn limit of an admitted restored upload (WS manager, under
        // uploadMutex): a test may shorten it.
        std::function<void(dstime& /*turnMaxDs*/)> onWsPinnedTurnMaxDs;
        // SDK-6775: the no-progress window after which a holder stuck inside a send gives its
        // turn away (WS manager, under uploadMutex): a test may shorten it.
        std::function<void(dstime& /*windowDs*/)> onWsSendStuckWindowDs;
        // A PUT restored from the transfer cache by startxfer (client thread): tag, its last access
        // time before and after startxfer stamps it, whether it kept a WS session URL, a
        // fingerprint of its key and IV (never the key) and whether the key / the IV is zero.
        std::function<void(int /*tag*/,
                           m_time_t /*lastAccessBefore*/,
                           m_time_t /*lastAccessAfter*/,
                           bool /*wsKept*/,
                           const std::string& /*keyFp*/,
                           bool /*keyZero*/,
                           bool /*ivZero*/)>
            onTransferRestored;
        // Self-locked (own mutex + locked move), like wsRecvSwallowHook above.
        WsUrlSeamHook wsUrlSeamHook;

        // SDK-6298 WS upload-quota ledger seams. All fire on the client thread with no
        // engine lock held.
        // Fired when a "tfs" quota query is issued (folders queried + generation).
        std::function<void(const std::vector<NodeHandle>&, std::uint64_t /*gen*/)> onWsTfsIssued;
        // Fired after the generation check and before apply, with every ref mutable so a
        // test can forge API_OK + synthetic balances and steer the reply (Apply/Drop/Requeue).
        std::function<void(std::uint64_t /*gen*/, Error&, WsTfsGroupBalances&, WsTfsReplyAction&)>
            onWsTfsResult;
        // Fired at each quota hold-state transition for a transfer.
        std::function<
            void(int /*transferTag*/, bool /*held*/, bool /*foreign*/, m_off_t /*availableBytes*/)>
            onWsQuotaHoldChanged;
        // Lets single-account tests classify an own pool as foreign to exercise the
        // foreign-only hold machinery (SDK-6610).
        std::function<void(NodeHandle /*folder*/, bool& /*foreign*/)> onWsQuotaClassifyPool;
        // Fired when a stale "tfs" reply is discarded by the generation check.
        std::function<void(std::uint64_t /*staleGen*/, std::uint64_t /*currentGen*/)>
            onWsTfsStaleDiscarded;
        // Fired per-File when an upload completion debits its quota pool.
        std::function<void(NodeHandle /*folder*/, m_off_t /*size*/, m_off_t /*remainingAfter*/)>
            onWsQuotaDeducted;

        // Allow tests to force legacy (buggy) sparse CRC offset computation in FileFingerprint.
        // When enabled, FileFingerprint uses `legacySparseOffset32Bug()` instead of the fixed
        // 64-bit math when sampling large files (sparse CRC).
        std::function<void(bool&)> onHookFileFingerprintUseLegacyBuggySparseCrc;
        // Allow to set device id to a specific value for testing purposes
        std::function<void(std::string& deviceId)> onHookDeviceId;
        std::function<void()> onHashcashCalculationStarted;
        // Called during generateMetaMac after reading each chunk. Allows tests to modify/lock
        // the file mid-computation to trigger read errors.
        std::function<void(const m_off_t currentOffset)> onMacGenerationChunkRead;
        // Called when an upload-dedup comparison starts. Allows tests to verify that cancellation
        // stops the candidate search without reopening the local file for another comparison.
        std::function<void()> onLocalFileNodeMacComparison;

        // Folder-upload testing: force per-node putnodes errors in the folder-creation
        // completion callback, to exercise partial-failure handling (some nodes fail while
        // the overall command returns API_OK).
        std::function<void(std::vector<NewNode>&)> onFolderUploadPutnodesResult;

        // Folder-upload testing: make an already-sent folder look missing on re-lookup, to
        // exercise the "created earlier but gone now" guard (e.g. deleted by another session).
        // Returns true to force the folder to be treated as not found.
        std::function<bool(const std::string& folderName)> onFolderUploadSimulateMissing;

        // Force a readahead allocation in RaidReq::procdata to fail, so that the raid request is
        // failed with API_EAGAIN and retried. Returns true to fail the allocation.
        std::function<bool(uint8_t part, m_off_t len)> onRaidReadaheadAllocFailure;

        // Called when a partial download is about to be performed, with the target node
        // and the requested length and offset.
        std::function<void(NodeHandle handle, std::uint64_t length, std::uint64_t offset)>
            onPartialDownload;

        // Make the setup of a connection that the local TCP server (HTTP, FTP, WebDAV) has just
        // accepted fail, so the teardown of a connection that never served a request can be
        // tested. Returns true to make the server drop the connection.
        std::function<bool()> onTcpServerSimulateAcceptFailure;

        // Called when a local TCP server connection has finished its asynchronous close. The
        // argument tells whether the server still owned the connection at that point, which is
        // the invariant that keeps the context alive while its close callbacks are pending.
        std::function<void(bool wasOwnedByServer)> onTcpServerConnectionClosed;

        // Called when FUSE starts a step of request processing, with the name of the step
        // (for example "getattr" or "read callback"). Allows tests to throw from that step.
        std::function<void(const char* step)> onFuseRequest;

    private:
        // Helper used by the move ctor/op=; callers MUST already hold the relevant mutex(es).
        // Must mention EVERY field above — missing one leaks on reset.
        void moveFieldsFrom(MegaTestHooks&& other) noexcept
        {
            onHttpReqPost = std::move(other.onHttpReqPost);
            onSetIsRaid = std::move(other.onSetIsRaid);
            onUploadChunkFailed = std::move(other.onUploadChunkFailed);
            onProgressCompletedUpdate = std::move(other.onProgressCompletedUpdate);
            onProgressContiguousUpdate = std::move(other.onProgressContiguousUpdate);
            onUploadChunkSucceeded = std::move(other.onUploadChunkSucceeded);
            onTransferReportProgress = std::move(other.onTransferReportProgress);
            onDownloadFailed = std::move(other.onDownloadFailed);
            interceptSCRequest = std::move(other.interceptSCRequest);
            interceptSCChunk = std::move(other.interceptSCChunk);
            interceptSCUserAlertsResponse = std::move(other.interceptSCUserAlertsResponse);
            onLimitMaxReqSize = std::move(other.onLimitMaxReqSize);
            onHookNumberOfConnections = std::move(other.onHookNumberOfConnections);
            onHookDownloadRequestSingleUrl = std::move(other.onHookDownloadRequestSingleUrl);
            onHookResetTransferLastAccessTime = std::move(other.onHookResetTransferLastAccessTime);
            interceptLocklessCSRequest = std::move(other.interceptLocklessCSRequest);
            onHttpReqFinish = std::move(other.onHttpReqFinish);
            onCurlGlobalCleanup = std::move(other.onCurlGlobalCleanup);
            onWsSendBoundaryForTesting = std::move(other.onWsSendBoundaryForTesting);
            onWsHandshake = std::move(other.onWsHandshake);
            onWsUploadSustainedHandshakeFailureWindowDs =
                std::move(other.onWsUploadSustainedHandshakeFailureWindowDs);
            onWsHandshakeFailureCandidateVeto = std::move(other.onWsHandshakeFailureCandidateVeto);
            onWsUploadBlockingReadForTesting = std::move(other.onWsUploadBlockingReadForTesting);
            onWsPastStopGateForTesting = std::move(other.onWsPastStopGateForTesting);
            onWsClientUseForTesting = std::move(other.onWsClientUseForTesting);
            onWsConfirmedMacsQueuedForTesting =
                std::move(other.onWsConfirmedMacsQueuedForTesting);
            onWsUploadFailureDetached = std::move(other.onWsUploadFailureDetached);
            onWsUploadCorruptToken = std::move(other.onWsUploadCorruptToken);
            onUploadTokenChunkMacs = std::move(other.onUploadTokenChunkMacs);
            onWsMergeIgnoredFoldedChunkMacs = std::move(other.onWsMergeIgnoredFoldedChunkMacs);
            onPendingUploadCompletion = std::move(other.onPendingUploadCompletion);
            onUploadPutnodesStarted = std::move(other.onUploadPutnodesStarted);
            onActionPacketProcessed = std::move(other.onActionPacketProcessed);
            onWsConnForceCloseNow = std::move(other.onWsConnForceCloseNow);
            onWsPoolReconnectAttempt = std::move(other.onWsPoolReconnectAttempt);
            onWsAckStallForceReconnect = std::move(other.onWsAckStallForceReconnect);
            onWsTailCompletionRecovery = std::move(other.onWsTailCompletionRecovery);
            onWsUploadDropCompletion = std::move(other.onWsUploadDropCompletion);
            onWsSilentByteShortfallRecovery = std::move(other.onWsSilentByteShortfallRecovery);
            onWsPurgeInflightForTesting = std::move(other.onWsPurgeInflightForTesting);
            onWsUploadCompletionPayloadLen = std::move(other.onWsUploadCompletionPayloadLen);
            onWsUploadAckStallTimeoutDs = std::move(other.onWsUploadAckStallTimeoutDs);
            onWsUploadTailCompletionTimeoutDs =
                std::move(other.onWsUploadTailCompletionTimeoutDs);
            onWsUploadVerifyHold = std::move(other.onWsUploadVerifyHold);
            onWsConnOpened = std::move(other.onWsConnOpened);
            onWsConnClosed = std::move(other.onWsConnClosed);
            onWsPinnedInvalidated = std::move(other.onWsPinnedInvalidated);
            onWsAdmissionReleased = std::move(other.onWsAdmissionReleased);
            onWsUscSizeClasses = std::move(other.onWsUscSizeClasses);
            onWsPoolFreshnessAgeDs = std::move(other.onWsPoolFreshnessAgeDs);
            onWsPinnedUrlAgeS = std::move(other.onWsPinnedUrlAgeS);
            onWsHonourRead = std::move(other.onWsHonourRead);
            onWsManagerPoll = std::move(other.onWsManagerPoll);
            onWsPinnedTurnMaxDs = std::move(other.onWsPinnedTurnMaxDs);
            onWsSendStuckWindowDs = std::move(other.onWsSendStuckWindowDs);
            onTransferRestored = std::move(other.onTransferRestored);
            wsUrlSeamHook = std::move(other.wsUrlSeamHook);
            onWsSessionUrlTransition = std::move(other.onWsSessionUrlTransition);
            onWsChunkSendOverquota = std::move(other.onWsChunkSendOverquota);
            onWsTeardownWorkerChurn = std::move(other.onWsTeardownWorkerChurn);
            onWsEngineQuiesceOutcome = std::move(other.onWsEngineQuiesceOutcome);
            onHeartbeatReceived = std::move(other.onHeartbeatReceived);
            interceptCSRequest = std::move(other.interceptCSRequest);
            onWsTfsIssued = std::move(other.onWsTfsIssued);
            onWsTfsResult = std::move(other.onWsTfsResult);
            onWsQuotaHoldChanged = std::move(other.onWsQuotaHoldChanged);
            onWsQuotaClassifyPool = std::move(other.onWsQuotaClassifyPool);
            onWsChunkSent = std::move(other.onWsChunkSent);
            onWsTfsStaleDiscarded = std::move(other.onWsTfsStaleDiscarded);
            onWsQuotaDeducted = std::move(other.onWsQuotaDeducted);
            onWsGateBackpressureSample = std::move(other.onWsGateBackpressureSample);
            onWsGateGoodputSample = std::move(other.onWsGateGoodputSample);
            // WsUploadServerEventHook already has its own locked move-assign.
            wsUploadServerEventHook = std::move(other.wsUploadServerEventHook);
            // WsSendFaultHook likewise has its own locked move-assign.
            wsSendFaultHook = std::move(other.wsSendFaultHook);
            // WsBudgetProbeHook likewise has its own locked move-assign.
            wsBudgetProbeHook = std::move(other.wsBudgetProbeHook);
            // WsRecvSwallowHook likewise has its own locked move-assign.
            wsRecvSwallowHook = std::move(other.wsRecvSwallowHook);
            onHookFileFingerprintUseLegacyBuggySparseCrc =
                std::move(other.onHookFileFingerprintUseLegacyBuggySparseCrc);
            onHookDeviceId = std::move(other.onHookDeviceId);
            onHashcashCalculationStarted = std::move(other.onHashcashCalculationStarted);
            onMacGenerationChunkRead = std::move(other.onMacGenerationChunkRead);
            onLocalFileNodeMacComparison = std::move(other.onLocalFileNodeMacComparison);
            onFolderUploadPutnodesResult = std::move(other.onFolderUploadPutnodesResult);
            onFolderUploadSimulateMissing = std::move(other.onFolderUploadSimulateMissing);
            onRaidReadaheadAllocFailure = std::move(other.onRaidReadaheadAllocFailure);
            onPartialDownload = std::move(other.onPartialDownload);
            onTcpServerSimulateAcceptFailure = std::move(other.onTcpServerSimulateAcceptFailure);
            onTcpServerConnectionClosed = std::move(other.onTcpServerConnectionClosed);
            onFuseRequest = std::move(other.onFuseRequest);
        }
    };

    extern MegaTestHooks globalMegaTestHooks;

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

    // O-13: all DEBUG_TEST_HOOK_* macros below use the copy-under-lock / invoke-outside-lock
    // idiom. They take a local copy of the std::function while holding globalMegaTestHooks.mMutex,
    // release the lock, then invoke the copy. This serializes reads against the whole-struct
    // assignment `globalMegaTestHooks = MegaTestHooks();` without holding the lock across the
    // callback (which prevents deadlock if the callback itself mutates globalMegaTestHooks).

    // allow the test client to skip an actual http request, and set the results directly.  The return statement, if activated, skips the http post()
    #define DEBUG_TEST_HOOK_HTTPREQ_POST(HTTPREQPTR) \
    do { \
        std::function<bool(HttpReq*)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onHttpReqPost; \
        } \
        if (_fn && _fn(HTTPREQPTR)) return; \
    } while (0)

    // allow the test client to confirm raid/nonraid is happening, or adjust the parameters of a raid download for smaller chunks etc
    #define DEBUG_TEST_HOOK_RAIDBUFFERMANAGER_SETISRAID(RAIDBUFMGRPTR) \
    do { \
        std::function<void(RaidBufferManager*)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onSetIsRaid; \
        } \
        if (_fn) _fn(RAIDBUFMGRPTR); \
    } while (0)

    // watch out for upload issues
    #define DEBUG_TEST_HOOK_UPLOADCHUNK_FAILED(X) \
    do { \
        std::function<void(error)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onUploadChunkFailed; \
        } \
        if (_fn) _fn(X); \
    } while (0)

    // option to simulate something after an uploaded chunk. Preserves the early-exit
    // semantics: if the hook returns false, the caller's enclosing function returns.
    #define DEBUG_TEST_HOOK_UPLOADCHUNK_SUCCEEDED(transfer, committer) \
    do { \
        std::function<bool(Transfer*, TransferDbCommitter&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onUploadChunkSucceeded; \
        } \
        if (_fn && !_fn((transfer), (committer))) return; \
    } while (0)

    // get transfer progress completed updates
#define DEBUG_TEST_HOOK_ON_PROGRESS_COMPLETED_UPDATE(p) \
    do { \
        std::function<void(const m_off_t)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onProgressCompletedUpdate; \
        } \
        if (_fn) _fn(p); \
    } while (0)

    // get transfer progress contiguous updates
#define DEBUG_TEST_HOOK_ON_PROGRESS_CONTIGUOUS_UPDATE(p) \
    do { \
        std::function<void(const m_off_t)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onProgressContiguousUpdate; \
        } \
        if (_fn) _fn(p); \
    } while (0)

    // get reports counts updates
#define DEBUG_TEST_HOOK_ON_TRANSFER_REPORT_PROGRESS(p, fp, pb) \
    do { \
        std::function<void(const double, const m_off_t, const m_off_t)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onTransferReportProgress; \
        } \
        if (_fn) _fn((p), (fp), (pb)); \
    } while (0)

    // watch out for download issues
    #define DEBUG_TEST_HOOK_DOWNLOAD_FAILED(X) \
    do { \
        std::function<void(error)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onDownloadFailed; \
        } \
        if (_fn) _fn(X); \
    } while (0)

    // limit max request size for TransferBufferManager (non-raid) or new RaidReq
    #define DEBUG_TEST_HOOK_LIMIT_MAX_REQ_SIZE(X) \
    do { \
        std::function<void(m_off_t&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onLimitMaxReqSize; \
        } \
        if (_fn) _fn(X); \
    } while (0)

    // Ensure new RaidReq number of connections is taken from the client's number of connections
    #define DEBUG_TEST_HOOK_NUMBER_OF_CONNECTIONS(connectionsInOutVar, clientNumberOfConnections) \
    do { \
        std::function<void(int&, unsigned)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onHookNumberOfConnections; \
        } \
        if (_fn) _fn((connectionsInOutVar), (clientNumberOfConnections)); \
    } while (0)

    // For CommandGetFile, so a raided file can request the unraided copy.
#define DEBUG_TEST_HOOK_DOWNLOAD_REQUEST_SINGLEURL(singleUrlFlag) \
    do { \
        std::function<void(bool&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onHookDownloadRequestSingleUrl; \
        } \
        if (_fn) _fn(singleUrlFlag); \
    } while (0)

#define DEBUG_TEST_HOOK_RESET_TRANSFER_LASTACCESSTIME(lastAccessTime) \
    do { \
        std::function<void(m_time_t&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onHookResetTransferLastAccessTime; \
        } \
        if (_fn) _fn(lastAccessTime); \
    } while (0)

#define DEBUG_TEST_HOOK_INTERCEPT_LOCKLESS_CS_REQUEST(pendingLocklessCS) \
    do { \
        std::function<void(std::unique_ptr<HttpReq>&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.interceptLocklessCSRequest; \
        } \
        if (_fn) _fn(pendingLocklessCS); \
    } while (0)

#define DEBUG_TEST_HOOK_INTERCEPT_CS_REQUEST(pendingCS) \
        { \
            if (globalMegaTestHooks.interceptCSRequest) \
                globalMegaTestHooks.interceptCSRequest(pendingCS); \
        }

#define DEBUG_TEST_HOOK_HTTPREQ_FINISH(HTTPSTATUS, CURLCODE, FAILED) \
    do { \
        std::function<void(const int, const unsigned, const bool)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onHttpReqFinish; \
        } \
        if (_fn) _fn((HTTPSTATUS), (CURLCODE), (FAILED)); \
    } while (0)

#define DEBUG_TEST_HOOK_CURL_GLOBAL_CLEANUP(REMAININGINSTANCES, PERFORMED) \
        do \
        { \
            std::function<void(int, bool)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onCurlGlobalCleanup; \
            } \
            if (_fn) \
                _fn((REMAININGINSTANCES), (PERFORMED)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_SEND_BOUNDARY(CONN, AFTERSEND, RES) \
        do \
        { \
            std::function<void(const void*, bool, int)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsSendBoundaryForTesting; \
            } \
            if (_fn) \
                _fn((CONN), (AFTERSEND), (RES)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_HEARTBEAT_RECEIVED(STATUSCODE, REQID) \
        { \
            if (globalMegaTestHooks.onHeartbeatReceived) \
                globalMegaTestHooks.onHeartbeatReceived((STATUSCODE), (REQID)); \
        }

#define DEBUG_TEST_HOOK_WS_HANDSHAKE(URL, TIMEOUTMS, ERRSTRING, SHOULDFAIL) \
    do { \
        std::function<bool(const std::string&, long, std::string&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsHandshake; \
        } \
        if (_fn) (SHOULDFAIL) = _fn((URL), (TIMEOUTMS), (ERRSTRING)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_SUSTAINED_HANDSHAKE_FAILURE_WINDOW_DS(WINDOWDS) \
    do { \
        std::function<void(dstime&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs; \
        } \
        if (_fn) _fn((WINDOWDS)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_ACKSTALL_TIMEOUT_DS(WINDOWDS) \
    do { \
        std::function<void(dstime&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadAckStallTimeoutDs; \
        } \
        if (_fn) _fn((WINDOWDS)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_TAILCOMPLETION_TIMEOUT_DS(WINDOWDS) \
    do { \
        std::function<void(dstime&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs; \
        } \
        if (_fn) _fn((WINDOWDS)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_COMPLETION_PAYLOAD_LEN(PAYLEN) \
    do { \
        std::function<void(int&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadCompletionPayloadLen; \
        } \
        if (_fn) _fn((PAYLEN)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_FAILURE_DETACHED(REASON, STILL_TRACKED) \
    do { \
        std::function<void(const char*, bool)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadFailureDetached; \
        } \
        if (_fn) _fn((REASON), (STILL_TRACKED)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_CORRUPT_TOKEN(FILENO, PAYLOAD, PAYLEN) \
    do { \
        std::function<bool(std::uint32_t, std::string&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsUploadCorruptToken; \
        } \
        if (_fn && _fn((FILENO), (PAYLOAD))) \
            (PAYLEN) = static_cast<int>((PAYLOAD).size()); \
    } while (0)

#define DEBUG_TEST_HOOK_UPLOAD_PUTNODES_STARTED(TAG) \
    do { \
        std::function<void(int)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onUploadPutnodesStarted; \
        } \
        if (_fn) _fn((TAG)); \
    } while (0)

// WSUPLOAD_SERVER_EVENT reads the self-locked WsUploadServerEventHook sub-object.
// evaluate() takes its own internal mutex, so no outer lock is needed here. The enclosing
// struct's move ctor/op= still acquire mMutex to keep the whole-struct assignment atomic.
#define DEBUG_TEST_HOOK_WSUPLOAD_SERVER_EVENT(FILENO, EVENT, CHUNKPOS, RESULT) \
        { \
            (RESULT) = globalMegaTestHooks.wsUploadServerEventHook.evaluate((FILENO), \
                                                                            (EVENT), \
                                                                            (CHUNKPOS)); \
        }

// WS_SEND_FAULT reads the self-locked WsSendFaultHook sub-object (own internal
// mutex), so no outer lock is needed. REMAINING is the current frame's unsent
// length; IDLEDS is the conn's inbound-idle age at this send attempt (S16
// stale-kill mode); on ForcePartial, FORCEDLEN receives a value in [1, REMAINING-1].
#define DEBUG_TEST_HOOK_WS_SEND_FAULT(REMAINING, IDLEDS, FORCEDLEN, RESULT) \
        { \
            (RESULT) = globalMegaTestHooks.wsSendFaultHook.evaluate((REMAINING), (IDLEDS), \
                                                                    (FORCEDLEN)); \
        }

#define DEBUG_TEST_HOOK_WS_RECV_SWALLOW(OUTBOOL) \
        { \
            (OUTBOOL) = globalMegaTestHooks.wsRecvSwallowHook.shouldSwallow(); \
        }

// WS_BUDGET_PROBE reads the self-locked WsBudgetProbeHook sub-object (own internal mutex);
// call sites run under the engine uploadMutex, so the hook records counters only (never
// calls engine APIs). Disarmed by default — one bool check per event.
#define DEBUG_TEST_HOOK_WS_BUDGET_PROBE(EVENT, BYTES) \
        { \
            globalMegaTestHooks.wsBudgetProbeHook.record((EVENT), \
                                                         static_cast<std::uint64_t>(BYTES)); \
        }

#define DEBUG_TEST_HOOK_WSCONN_FORCE_CLOSE_NOW(CONNPTR, POOLPTR, POOLURL, OUTBOOL) \
    do { \
        std::function<bool(ws::WsConn*, ws::WsPool*, const std::string&)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsConnForceCloseNow; \
        } \
        if (_fn) (OUTBOOL) = _fn((CONNPTR), (POOLPTR), (POOLURL)); \
    } while (0)

#define DEBUG_TEST_HOOK_WSPOOL_RECONNECT_ATTEMPT(POOLPTR, RETRYCOUNT, FIRSTFAILUREDS) \
    do { \
        std::function<void(ws::WsPool*, unsigned, dstime)> _fn; \
        { \
            std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
            _fn = globalMegaTestHooks.onWsPoolReconnectAttempt; \
        } \
        if (_fn) _fn((POOLPTR), (RETRYCOUNT), (FIRSTFAILUREDS)); \
    } while (0)

    // C-7 (SDK-5360 fu8 S12): escalation-gate candidate veto. OUTVETO is only written when a
    // hook is installed, so the uninstalled path is byte-identical to pre-seam behavior.
#define DEBUG_TEST_HOOK_WS_HANDSHAKE_FAILURE_CANDIDATE_VETO(POOLPTR, FILENO, OUTVETO) \
        do \
        { \
            std::function<bool(ws::WsPool*, std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsHandshakeFailureCandidateVeto; \
            } \
            if (_fn) \
                (OUTVETO) = _fn((POOLPTR), (FILENO)); \
        } \
        while (0)

    // S12 Cluster-E repro seam: fired on readData's first-open path with the engine mutex
    // released and ActiveIOGuard held (the test's lambda sleeps = a stuck FS read).
#define DEBUG_TEST_HOOK_WS_CONFIRMED_MACS_QUEUED(FILENO, QUEUEDMAPS) \
        do \
        { \
            std::function<void(std::uint32_t, std::size_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsConfirmedMacsQueuedForTesting; \
            } \
            if (_fn) \
                _fn((FILENO), (QUEUEDMAPS)); \
        } while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_BLOCKING_READ(FILENO) \
        do \
        { \
            std::function<void(std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsUploadBlockingReadForTesting; \
            } \
            if (_fn) \
                _fn((FILENO)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_PAST_STOP_GATE(SITE, ID) \
        do \
        { \
            std::function<void(WsClientUseSite, std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPastStopGateForTesting; \
            } \
            if (_fn) \
                _fn((SITE), (ID)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_CLIENT_USE(SITE, ID, OUT_BAIL) \
        do \
        { \
            std::function<bool(WsClientUseSite, std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsClientUseForTesting; \
            } \
            if (_fn) \
                (OUT_BAIL) = _fn((SITE), (ID)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_ACKSTALL_FORCE_RECONNECT(CONNPTR, POOLPTR) \
        do \
        { \
            std::function<void(ws::WsConn*, ws::WsPool*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsAckStallForceReconnect; \
            } \
            if (_fn) \
                _fn((CONNPTR), (POOLPTR)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_TAILCOMPLETION_RECOVERY(FILENO, POOLPTR) \
        do \
        { \
            std::function<void(std::uint32_t, ws::WsPool*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsTailCompletionRecovery; \
            } \
            if (_fn) \
                _fn((FILENO), (POOLPTR)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WSUPLOAD_DROP_COMPLETION(FILENO, DROPPED) \
        do \
        { \
            std::function<bool(std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsUploadDropCompletion; \
            } \
            if (_fn) \
                (DROPPED) = _fn((FILENO)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_SILENT_BYTE_SHORTFALL_RECOVERY(FILENO, POOLPTR) \
        do \
        { \
            std::function<void(std::uint32_t, ws::WsPool*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsSilentByteShortfallRecovery; \
            } \
            if (_fn) \
                _fn((FILENO), (POOLPTR)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_PURGE_INFLIGHT(FILENO, OUT_PURGE) \
        do \
        { \
            std::function<bool(std::uint32_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPurgeInflightForTesting; \
            } \
            if (_fn) \
                (OUT_PURGE) = _fn((FILENO)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_SESSION_URL_TRANSITION(TAG, OLDURL, NEWURL, REASON) \
        do \
        { \
            std::function<void(int, const std::string&, const std::string&, const char*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsSessionUrlTransition; \
            } \
            if (_fn) \
                _fn((TAG), (OLDURL), (NEWURL), (REASON)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_TEARDOWN_WORKER_CHURN(COUNT) \
        do \
        { \
            std::function<void(std::uint64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsTeardownWorkerChurn; \
            } \
            if (_fn) \
                _fn((COUNT)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_ENGINE_QUIESCE_OUTCOME(QUIESCED, LIVEWORKERS, ELAPSEDMS) \
        do \
        { \
            std::function<void(bool, int, std::int64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsEngineQuiesceOutcome; \
            } \
            if (_fn) \
                _fn((QUIESCED), (LIVEWORKERS), (ELAPSEDMS)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_CHUNK_SEND_OVERQUOTA(TAG, OUT_INJECT_OVERQUOTA) \
        do \
        { \
            std::function<bool(int)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsChunkSendOverquota; \
            } \
            if (_fn) \
                (OUT_INJECT_OVERQUOTA) = _fn((TAG)); \
        } \
        while (0)

    // SDK-6600 per-frame wire observer. LOCALPATH is only evaluated when a hook is installed,
    // so the uninstalled path costs one lock and one empty-function copy per frame.
#define DEBUG_TEST_HOOK_WS_CHUNK_SENT(URL, FILENO, POS, LEN, LOCALPATH) \
        do \
        { \
            std::function< \
                void(const std::string&, std::uint32_t, m_off_t, int, const std::string&)> \
                _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsChunkSent; \
            } \
            if (_fn) \
                _fn((URL), (FILENO), (POS), (LEN), (LOCALPATH)); \
        } \
        while (0)

    // SDK-6298 WS upload-quota ledger hooks. Copy-under-lock / invoke-outside-lock
    // like every other hook; all fire on the client thread with no engine lock held.
#define DEBUG_TEST_HOOK_WS_TFS_ISSUED(FOLDERS, GEN) \
        do \
        { \
            std::function<void(const std::vector<NodeHandle>&, std::uint64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsTfsIssued; \
            } \
            if (_fn) \
                _fn((FOLDERS), (GEN)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_TFS_RESULT(GEN, ERR, GROUPS, ACTION) \
        do \
        { \
            std::function<void(std::uint64_t, Error&, WsTfsGroupBalances&, WsTfsReplyAction&)> \
                _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsTfsResult; \
            } \
            if (_fn) \
                _fn((GEN), (ERR), (GROUPS), (ACTION)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_QUOTA_HOLD_CHANGED(TAG, HELD, FOREIGN, AVAIL) \
        do \
        { \
            std::function<void(int, bool, bool, m_off_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsQuotaHoldChanged; \
            } \
            if (_fn) \
                _fn((TAG), (HELD), (FOREIGN), (AVAIL)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_QUOTA_CLASSIFY_POOL(H, FOREIGN) \
        do \
        { \
            std::function<void(NodeHandle, bool&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsQuotaClassifyPool; \
            } \
            if (_fn) \
                _fn((H), (FOREIGN)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_TFS_STALE_DISCARDED(STALE, CURRENT) \
        do \
        { \
            std::function<void(std::uint64_t, std::uint64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsTfsStaleDiscarded; \
            } \
            if (_fn) \
                _fn((STALE), (CURRENT)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_QUOTA_DEDUCTED(H, SIZE, REMAINING) \
        do \
        { \
            std::function<void(NodeHandle, m_off_t, m_off_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsQuotaDeducted; \
            } \
            if (_fn) \
                _fn((H), (SIZE), (REMAINING)); \
        } \
        while (0)

    // Goodput-gate v2 controller-input seams (SDK-5360 QCT-K). Copy-under-lock / invoke-outside-
    // lock like every other hook; the callbacks only write their out-params, so they cannot
    // re-enter uploadMutex. POOLPTR is passed as a const void* identity token.
#define DEBUG_TEST_HOOK_WS_GATE_BP_SAMPLE(POOLPTR, OPEN, BP) \
        do \
        { \
            std::function<void(const void*, unsigned, unsigned&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsGateBackpressureSample; \
            } \
            if (_fn) \
                _fn((POOLPTR), (OPEN), (BP)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_GATE_GOODPUT(POOLPTR, CONNS, BPS, OUT_OVERRIDDEN) \
        do \
        { \
            std::function<void(const void*, unsigned, double&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsGateGoodputSample; \
            } \
            if (_fn) \
            { \
                _fn((POOLPTR), (CONNS), (BPS)); \
                /* A synthetic goodput signal IS the evidence: the controller's min-event \
                   sufficiency checks are bypassed so hook-driven tests stay deterministic \
                   and time-bounded (real acks at a test throttle are minutes apart). */ \
                (OUT_OVERRIDDEN) = true; \
            } \
        } \
        while (0)

    // SDK-6775 seams. Observers and value seams use the copy-under-lock / invoke-outside-lock
    // idiom; their argument expressions are evaluated only when a hook is installed. The
    // WsUrlSeamHook macros read its armed count first and skip its lock when nothing is armed.
#define DEBUG_TEST_HOOK_WS_CONN_OPENED(EV) \
        do \
        { \
            std::function<void(const WsConnEventForTesting&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsConnOpened; \
            } \
            if (_fn) \
                _fn((EV)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_CONN_CLOSED(EV, REASON) \
        do \
        { \
            std::function<void(const WsConnEventForTesting&, const char*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsConnClosed; \
            } \
            if (_fn) \
                _fn((EV), (REASON)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_PINNED_INVALIDATED(URLH, REASON) \
        do \
        { \
            std::function<void(const std::string&, const char*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPinnedInvalidated; \
            } \
            if (_fn) \
                _fn((URLH), (REASON)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_ADMISSION_RELEASED(URLH, REASON) \
        do \
        { \
            std::function<void(const std::string&, const char*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsAdmissionReleased; \
            } \
            if (_fn) \
                _fn((URLH), (REASON)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_USC_SIZE_CLASSES(URLS, DROP) \
        do \
        { \
            std::function<void(std::vector<std::pair<std::string, m_off_t>>&, bool&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsUscSizeClasses; \
            } \
            if (_fn) \
                _fn((URLS), (DROP)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_POOL_FRESHNESS_AGE_DS(POOLPTR, AGEDS) \
        do \
        { \
            std::function<void(const void*, dstime&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPoolFreshnessAgeDs; \
            } \
            if (_fn) \
                _fn((POOLPTR), (AGEDS)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_PINNED_URL_AGE_S(URL, AGES) \
        do \
        { \
            std::function<void(const std::string&, m_time_t&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPinnedUrlAgeS; \
            } \
            if (_fn) \
                _fn((URL), (AGES)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_HONOUR_READ(CONN, URL) \
        do \
        { \
            std::function<void(const void*, const std::string&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsHonourRead; \
            } \
            if (_fn) \
                _fn((CONN), (URL)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_MANAGER_POLL() \
        do \
        { \
            std::function<void()> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsManagerPoll; \
            } \
            if (_fn) \
                _fn(); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_PINNED_TURN_MAX_DS(TURNMAXDS) \
        do \
        { \
            std::function<void(dstime&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsPinnedTurnMaxDs; \
            } \
            if (_fn) \
                _fn((TURNMAXDS)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_SEND_STUCK_WINDOW_DS(WINDOWDS) \
        do \
        { \
            std::function<void(dstime&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onWsSendStuckWindowDs; \
            } \
            if (_fn) \
                _fn((WINDOWDS)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_TRANSFER_RESTORED(TAG, BEFORE, AFTER, WSKEPT, KEYFP, KEYZERO, IVZERO) \
        do \
        { \
            std::function<void(int, m_time_t, m_time_t, bool, const std::string&, bool, bool)> \
                _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onTransferRestored; \
            } \
            if (_fn) \
                _fn((TAG), (BEFORE), (AFTER), (WSKEPT), (KEYFP), (KEYZERO), (IVZERO)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_WS_URL_SEND_GATE(CONN, URL, ACCEPTED, OUT_BLOCKED) \
        { \
            if (globalMegaTestHooks.wsUrlSeamHook.anyArmed()) \
                (OUT_BLOCKED) = \
                    globalMegaTestHooks.wsUrlSeamHook.sendBlocked((CONN), (URL), (ACCEPTED)); \
        }

#define DEBUG_TEST_HOOK_WS_URL_SEND_BLOCK(CONN, URL, FRAME_BYTES, STOP_REQUESTED) \
        { \
            if (globalMegaTestHooks.wsUrlSeamHook.anyArmed()) \
                globalMegaTestHooks.wsUrlSeamHook.sendBlockWait((CONN), \
                                                                (URL), \
                                                                (FRAME_BYTES), \
                                                                (STOP_REQUESTED)); \
        }

#define DEBUG_TEST_HOOK_WS_URL_RECV_SWALLOW(CONN, URL, OUTBOOL) \
        { \
            if (!(OUTBOOL) && globalMegaTestHooks.wsUrlSeamHook.anyArmed()) \
                (OUTBOOL) = globalMegaTestHooks.wsUrlSeamHook.swallowRecv((CONN), (URL)); \
        }

#define DEBUG_TEST_HOOK_FILEFINGERPRINT_USE_LEGACY_BUGGY_SPARSE_CRC(FLAG) \
        do \
        { \
            std::function<void(bool&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onHookFileFingerprintUseLegacyBuggySparseCrc; \
            } \
            if (_fn) \
                _fn((FLAG)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_DEVICE_ID(DEVICEID) \
        do \
        { \
            std::function<void(std::string&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onHookDeviceId; \
            } \
            if (_fn) \
                _fn((DEVICEID)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_HASHCASH_CALCULATION_STARTED \
        do \
        { \
            std::function<void()> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onHashcashCalculationStarted; \
            } \
            if (_fn) \
                _fn(); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_MAC_GENERATION_CHUNK_READ(OFFSET) \
        do \
        { \
            std::function<void(const m_off_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onMacGenerationChunkRead; \
            } \
            if (_fn) \
                _fn((OFFSET)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_LOCAL_FILE_NODE_MAC_COMPARISON \
        do \
        { \
            std::function<void()> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onLocalFileNodeMacComparison; \
            } \
            if (_fn) \
                _fn(); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_FOLDER_UPLOAD_PUTNODES_RESULT(NN) \
        do \
        { \
            std::function<void(std::vector<NewNode>&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onFolderUploadPutnodesResult; \
            } \
            if (_fn) \
                _fn((NN)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_FOLDER_UPLOAD_SIMULATE_MISSING(FOLDERNAME, MEGANODE, SENT) \
        do \
        { \
            std::function<bool(const std::string&)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onFolderUploadSimulateMissing; \
            } \
            if ((SENT) && (MEGANODE) && _fn && _fn((FOLDERNAME))) \
            { \
                (MEGANODE).reset(); \
            } \
        } \
        while (0)

#define DEBUG_TEST_HOOK_RAID_READAHEAD_ALLOC_FAILURE(PART, LEN, OUT_FAIL_ALLOC) \
        do \
        { \
            std::function<bool(uint8_t, m_off_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onRaidReadaheadAllocFailure; \
            } \
            if (_fn) \
                (OUT_FAIL_ALLOC) = _fn((PART), (LEN)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_PARTIAL_DOWNLOAD(H, L, O) \
        do \
        { \
            std::function<void(NodeHandle, std::uint64_t, std::uint64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onPartialDownload; \
            } \
            if (_fn) \
                _fn((H), (L), (O)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_TCP_SERVER_SIMULATE_ACCEPT_FAILURE(OUT_FAIL) \
        do \
        { \
            std::function<bool()> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onTcpServerSimulateAcceptFailure; \
            } \
            if (_fn) \
                (OUT_FAIL) = _fn(); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_TCP_SERVER_CONNECTION_CLOSED(WASOWNED) \
        do \
        { \
            std::function<void(bool)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onTcpServerConnectionClosed; \
            } \
            if (_fn) \
                _fn((WASOWNED)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_ACTION_PACKET_PROCESSED(CLIENT, NAME) \
        do \
        { \
            std::function<void(MegaClient*, std::uint64_t)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onActionPacketProcessed; \
            } \
            if (_fn) \
                _fn((CLIENT), (NAME)); \
        } \
        while (0)

#define DEBUG_TEST_HOOK_FUSE_REQUEST(TYPE) \
        do \
        { \
            std::function<void(const char*)> _fn; \
            { \
                std::lock_guard<std::mutex> _g(globalMegaTestHooks.mMutex); \
                _fn = globalMegaTestHooks.onFuseRequest; \
            } \
            if (_fn) \
                _fn((TYPE)); \
        } \
        while (0)
#else
    #define DEBUG_TEST_HOOK_HTTPREQ_POST(x)
    #define DEBUG_TEST_HOOK_RAIDBUFFERMANAGER_SETISRAID(x)
    #define DEBUG_TEST_HOOK_UPLOADCHUNK_FAILED(X)
    #define DEBUG_TEST_HOOK_UPLOADCHUNK_SUCCEEDED(transfer, committer)
    #define DEBUG_TEST_HOOK_DOWNLOAD_FAILED(X)
    #define DEBUG_TEST_HOOK_LIMIT_MAX_REQ_SIZE(X)
    #define DEBUG_TEST_HOOK_NUMBER_OF_CONNECTIONS(connectionsInOutVar, clientNumberOfConnections)
#define DEBUG_TEST_HOOK_ON_PROGRESS_COMPLETED_UPDATE(p)
#define DEBUG_TEST_HOOK_ON_PROGRESS_CONTIGUOUS_UPDATE(p)
#define DEBUG_TEST_HOOK_ON_TRANSFER_REPORT_PROGRESS(p, fp, pb)
#define DEBUG_TEST_HOOK_DOWNLOAD_REQUEST_SINGLEURL(singleUrlFlag)
#define DEBUG_TEST_HOOK_RESET_TRANSFER_LASTACCESSTIME(lastAccessTime)
#define DEBUG_TEST_HOOK_INTERCEPT_LOCKLESS_CS_REQUEST(pendingLocklessCS)
#define DEBUG_TEST_HOOK_INTERCEPT_CS_REQUEST(pendingCS)
#define DEBUG_TEST_HOOK_HTTPREQ_FINISH(HTTPSTATUS, CURLCODE, FAILED)
#define DEBUG_TEST_HOOK_CURL_GLOBAL_CLEANUP(REMAININGINSTANCES, PERFORMED)
#define DEBUG_TEST_HOOK_WS_SEND_BOUNDARY(CONN, AFTERSEND, RES)
#define DEBUG_TEST_HOOK_HEARTBEAT_RECEIVED(STATUSCODE, REQID)
#define DEBUG_TEST_HOOK_WS_HANDSHAKE(URL, TIMEOUTMS, ERRSTRING, SHOULDFAIL)
#define DEBUG_TEST_HOOK_WSUPLOAD_SUSTAINED_HANDSHAKE_FAILURE_WINDOW_DS(WINDOWDS)
#define DEBUG_TEST_HOOK_WSUPLOAD_ACKSTALL_TIMEOUT_DS(WINDOWDS)
#define DEBUG_TEST_HOOK_WSUPLOAD_TAILCOMPLETION_TIMEOUT_DS(WINDOWDS)
#define DEBUG_TEST_HOOK_WSUPLOAD_COMPLETION_PAYLOAD_LEN(PAYLEN)
#define DEBUG_TEST_HOOK_WSUPLOAD_FAILURE_DETACHED(REASON, STILL_TRACKED)
#define DEBUG_TEST_HOOK_WSUPLOAD_CORRUPT_TOKEN(FILENO, PAYLOAD, PAYLEN)
#define DEBUG_TEST_HOOK_UPLOAD_PUTNODES_STARTED(TAG)
#define DEBUG_TEST_HOOK_WSUPLOAD_SERVER_EVENT(FILENO, EVENT, CHUNKPOS, RESULT)
#define DEBUG_TEST_HOOK_WS_SEND_FAULT(REMAINING, IDLEDS, FORCEDLEN, RESULT)
#define DEBUG_TEST_HOOK_WS_RECV_SWALLOW(OUTBOOL)
#define DEBUG_TEST_HOOK_WS_BUDGET_PROBE(EVENT, BYTES)
#define DEBUG_TEST_HOOK_WSCONN_FORCE_CLOSE_NOW(CONNPTR, POOLPTR, POOLURL, OUTBOOL)
#define DEBUG_TEST_HOOK_WSPOOL_RECONNECT_ATTEMPT(POOLPTR, RETRYCOUNT, FIRSTFAILUREDS)
#define DEBUG_TEST_HOOK_WS_HANDSHAKE_FAILURE_CANDIDATE_VETO(POOLPTR, FILENO, OUTVETO)
#define DEBUG_TEST_HOOK_WSUPLOAD_BLOCKING_READ(FILENO)
#define DEBUG_TEST_HOOK_WS_PAST_STOP_GATE(SITE, ID)
#define DEBUG_TEST_HOOK_WS_CLIENT_USE(SITE, ID, OUT_BAIL)
#define DEBUG_TEST_HOOK_WS_CONFIRMED_MACS_QUEUED(FILENO, QUEUEDMAPS)
#define DEBUG_TEST_HOOK_WS_ACKSTALL_FORCE_RECONNECT(CONNPTR, POOLPTR)
#define DEBUG_TEST_HOOK_WS_TAILCOMPLETION_RECOVERY(FILENO, POOLPTR)
#define DEBUG_TEST_HOOK_WSUPLOAD_DROP_COMPLETION(FILENO, DROPPED)
#define DEBUG_TEST_HOOK_WS_SILENT_BYTE_SHORTFALL_RECOVERY(FILENO, POOLPTR)
#define DEBUG_TEST_HOOK_WS_PURGE_INFLIGHT(FILENO, OUT_PURGE)
#define DEBUG_TEST_HOOK_WS_SESSION_URL_TRANSITION(TAG, OLDURL, NEWURL, REASON)
#define DEBUG_TEST_HOOK_WS_CHUNK_SEND_OVERQUOTA(TAG, OUT_INJECT_OVERQUOTA)
#define DEBUG_TEST_HOOK_WS_CHUNK_SENT(URL, FILENO, POS, LEN, LOCALPATH)
#define DEBUG_TEST_HOOK_WS_TEARDOWN_WORKER_CHURN(COUNT)
#define DEBUG_TEST_HOOK_WS_ENGINE_QUIESCE_OUTCOME(QUIESCED, LIVEWORKERS, ELAPSEDMS)
#define DEBUG_TEST_HOOK_WS_TFS_ISSUED(FOLDERS, GEN)
#define DEBUG_TEST_HOOK_WS_TFS_RESULT(GEN, ERR, GROUPS, ACTION)
#define DEBUG_TEST_HOOK_WS_QUOTA_HOLD_CHANGED(TAG, HELD, FOREIGN, AVAIL)
#define DEBUG_TEST_HOOK_WS_QUOTA_CLASSIFY_POOL(H, FOREIGN)
#define DEBUG_TEST_HOOK_WS_TFS_STALE_DISCARDED(STALE, CURRENT)
#define DEBUG_TEST_HOOK_WS_QUOTA_DEDUCTED(H, SIZE, REMAINING)
#define DEBUG_TEST_HOOK_WS_GATE_BP_SAMPLE(POOLPTR, OPEN, BP)
#define DEBUG_TEST_HOOK_WS_GATE_GOODPUT(POOLPTR, CONNS, BPS, OUT_OVERRIDDEN)
#define DEBUG_TEST_HOOK_WS_CONN_OPENED(EV)
#define DEBUG_TEST_HOOK_WS_CONN_CLOSED(EV, REASON)
#define DEBUG_TEST_HOOK_WS_PINNED_INVALIDATED(URLH, REASON)
#define DEBUG_TEST_HOOK_WS_ADMISSION_RELEASED(URLH, REASON)
#define DEBUG_TEST_HOOK_WS_USC_SIZE_CLASSES(URLS, DROP)
#define DEBUG_TEST_HOOK_WS_POOL_FRESHNESS_AGE_DS(POOLPTR, AGEDS)
#define DEBUG_TEST_HOOK_WS_PINNED_URL_AGE_S(URL, AGES)
#define DEBUG_TEST_HOOK_WS_HONOUR_READ(CONN, URL)
#define DEBUG_TEST_HOOK_WS_MANAGER_POLL()
#define DEBUG_TEST_HOOK_WS_PINNED_TURN_MAX_DS(TURNMAXDS)
#define DEBUG_TEST_HOOK_WS_SEND_STUCK_WINDOW_DS(WINDOWDS)
#define DEBUG_TEST_HOOK_TRANSFER_RESTORED(TAG, BEFORE, AFTER, WSKEPT, KEYFP, KEYZERO, IVZERO)
#define DEBUG_TEST_HOOK_WS_URL_SEND_GATE(CONN, URL, ACCEPTED, OUT_BLOCKED)
#define DEBUG_TEST_HOOK_WS_URL_SEND_BLOCK(CONN, URL, FRAME_BYTES, STOP_REQUESTED)
#define DEBUG_TEST_HOOK_WS_URL_RECV_SWALLOW(CONN, URL, OUTBOOL)
#define DEBUG_TEST_HOOK_FILEFINGERPRINT_USE_LEGACY_BUGGY_SPARSE_CRC(FLAG)
#define DEBUG_TEST_HOOK_DEVICE_ID(DEVICEID)
#define DEBUG_TEST_HOOK_HASHCASH_CALCULATION_STARTED
#define DEBUG_TEST_HOOK_MAC_GENERATION_CHUNK_READ(OFFSET)
#define DEBUG_TEST_HOOK_LOCAL_FILE_NODE_MAC_COMPARISON
#define DEBUG_TEST_HOOK_FOLDER_UPLOAD_PUTNODES_RESULT(NN)
#define DEBUG_TEST_HOOK_FOLDER_UPLOAD_SIMULATE_MISSING(FOLDERNAME, MEGANODE, SENT)
#define DEBUG_TEST_HOOK_RAID_READAHEAD_ALLOC_FAILURE(PART, LEN, OUT_FAIL_ALLOC)
#define DEBUG_TEST_HOOK_PARTIAL_DOWNLOAD(H, L, O)
#define DEBUG_TEST_HOOK_TCP_SERVER_SIMULATE_ACCEPT_FAILURE(OUT_FAIL)
#define DEBUG_TEST_HOOK_TCP_SERVER_CONNECTION_CLOSED(WASOWNED)
#define DEBUG_TEST_HOOK_ACTION_PACKET_PROCESSED(CLIENT, NAME)
#define DEBUG_TEST_HOOK_FUSE_REQUEST(TYPE)
#endif

} // namespace

#endif
