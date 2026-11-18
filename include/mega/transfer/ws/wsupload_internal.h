/**
 * @file include/mega/transfer/ws/wsupload_internal.h
 * @brief File-internal types and helpers shared by the websocket-upload
 *        engine implementation. Defines kMiB, WSUPLOAD_CURL_MULTI_POLL_MS,
 *        the WSUPLOAD_TRACE macro, SteadyTime, ScopedUnlock, CRC32, and the
 *        WsBuf/WsChunk/ChunkHeader/ChunkFingerprintMacUpdate/WsConn/
 *        WsPoolThread/WsPool struct cluster.
 *
 *        SDK-internal architecture header under `include/mega/transfer/ws/`
 *        alongside `ws_encryption.h` and `ws_pool_mgr.h`. Sibling translation
 *        units in `src/transfer/ws/` (wsupload.cpp, ws_curl.cpp, ws_conn.cpp,
 *        ws_pool.cpp, ws_pool_mgr.cpp, ws_upload_file.cpp) include it as
 *        `#include "mega/transfer/ws/wsupload_internal.h"`.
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

#ifndef MEGA_TRANSFER_WS_WSUPLOAD_INTERNAL_H
#define MEGA_TRANSFER_WS_WSUPLOAD_INTERNAL_H 1

#ifdef MEGA_USE_WSUPLOAD

#include "mega/logging.h"
#include "mega/transfer/ws/ws_curl_handles.h" // WsCurlHandles, destroyWsCurlHandles, kWsCurlPollSliceMs
#include "mega/transfer/ws/ws_pool_mgr.h"
#include "mega/transfer/ws/ws_restore_policy.h" // PinnedStallState, WsCloseReason, wsUrlHash8
#include "mega/types.h" // chunkmac_map, dstime, m_off_t
#include "mega/wsupload.h" // UploadEngine, InboundFrameValidationResult, etc.

#include <curl/curl.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef> // offsetof
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#include <zlib.h>

namespace mega
{
namespace ws
{

// Full definition of `class WsUploadFile` lives in
// include/mega/transfer/ws/ws_upload_file.h. The public header
// include/mega/transfer/ws/ws_pool_mgr.h declares its own
// `class WsUploadFile;` forward declaration for the `std::unordered_set<
// WsUploadFile*> mActiveFiles;` member; consumers of this internal header
// that need the full type include "mega/transfer/ws/ws_upload_file.h" directly.

// FailReason is shared between the WsUploadFile inline `uploadFailed` body
// (in include/mega/transfer/ws/ws_upload_file.h) and the WsConn::failFileLocked
// body (in src/transfer/ws/ws_conn.cpp). Defined here so the forward decl
// alone (insufficient) becomes a full definition for all consumers.
enum class FailReason : std::uint8_t
{
    ServerError,
    OpenFailed,
    ReadFailed,
    StateLost,
    Protocol,
    CrcFailed,
    Unknown
};

// ---------- WSUPLOAD_TRACE macro ----------
// Quiet by default in Release/Debug. Set MEGA_WSUPLOAD_TRACE_LOGS=1 at compile
// time to surface the per-chunk/per-conn tracing as LOG_debug entries.
#ifndef MEGA_WSUPLOAD_TRACE_LOGS
#define MEGA_WSUPLOAD_TRACE_LOGS 0
#endif

#if MEGA_WSUPLOAD_TRACE_LOGS
#define WSUPLOAD_TRACE LOG_debug
#else
#define WSUPLOAD_TRACE if (true) {} else LOG_debug
#endif

// ---------- small time helper (deciseconds) ----------
// kDsPerSecond / kMsPerDeciSecond and the secondsToDs / msToDs / dsToMs helpers
// live in include/mega/transfer/ws/ws_pool_mgr.h so that WsPoolMgr's
// secondsToDs(...) constexpr member initialisers resolve from that header.

struct SteadyTime
{
    static dstime ds()
    {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        const dstime v = msToDs(ms);
        return v ? v : 1; // never return 0 (0 used as sentinel)
    }

    static void sleep_ds(const dstime ds)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(dsToMs(ds)));
    }

    static std::int32_t difference(const dstime a, const dstime b)
    {
        return static_cast<std::int32_t>(a - b);
    }
};

// Block timeout for curl_multi_poll() in the WsPoolMgr IO loop. Caps the time
// the manager thread waits for socket activity per iteration; bounded so that
// stop signals (mStopping) and refresh-timer expiries are honoured promptly.
// One value for every SDK-driven curl_multi_poll in the engine (the WS handshake
// loop uses the same constant, see ws_curl_handles.h).
constexpr int WSUPLOAD_CURL_MULTI_POLL_MS = kWsCurlPollSliceMs;

// Mebibyte (2^20). Used for chunk-size constants and the per-chunk send buffer.
constexpr int kMiB = 1048576;

// ---------- RAII helper: temporarily release a unique_lock and re-acquire it on scope exit ----------
class ScopedUnlock
{
public:
    explicit ScopedUnlock(std::unique_lock<std::mutex>& lock):
        mLock(lock),
        mWasLocked(lock.owns_lock())
    {
        if (mWasLocked)
        {
            mLock.unlock();
        }
    }

    ~ScopedUnlock()
    {
        if (mWasLocked)
        {
            mLock.lock();
        }
    }

    ScopedUnlock(const ScopedUnlock&) = delete;
    ScopedUnlock& operator=(const ScopedUnlock&) = delete;

private:
    std::unique_lock<std::mutex>& mLock;
    bool mWasLocked{false};
};

// ---------- CRC32 wrapper ----------
struct CRC32
{
    static std::uint32_t crc32b(const char* data, const int len, const std::uint32_t seed = 0)
    {
        return static_cast<std::uint32_t>(
            ::crc32(seed, reinterpret_cast<const Bytef*>(data), static_cast<uInt>(len)));
    }
};

// ---------- forward decls ----------
struct WsPool;
struct WsConn;
struct WsPoolThread;

// ---------- WS payloads ----------
#pragma pack(push, 1)

struct ChunkHeader
{
    std::uint32_t fileno;
    m_off_t pos;
    int len;
    std::uint32_t crc;
};

#pragma pack(pop)

struct WsChunk
{
    m_off_t pos{0};
    int len{0};
    std::uint32_t fileno{0};
    // Number of times this chunk has been requeued via retryChunkLocked (opcode 3
    // CrcFailed). Value travels with the chunk through mToResend and mChunksInFlight.
    unsigned retryCount{0};
    // SDK-6775: when the chunk last entered a connection's mChunksInFlight (SteadyTime::ds(),
    // uploadMutex held), re-stamped at every staging; 0 = never staged.
    dstime stagedDs{0};
};

struct WsBuf
{
    char buf[20 + kMiB];
    int mSendPos{0};
    int mDataLen{0};
    // True once curl_ws_send accepted PART of this frame (sent < remaining) but the
    // frame is not yet complete. While set, the libcurl easy holds in-progress frame
    // state (enc.payload_remain / sendbuf) that MUST NOT survive a reconnect: closeWS()
    // drops it and the whole chunk is requeued (fix #6). Cleared by reset().
    bool mFrameInProgress{false};

    void add(const char* data, const int len)
    {
        assert((len >= 0) && len <= (static_cast<int>(sizeof(buf)) - mDataLen));

        std::memcpy(buf + mDataLen, data, static_cast<size_t>(len));
        mDataLen += len;
    }

    void reset()
    {
        mSendPos = 0;
        mDataLen = 0;
        mFrameInProgress = false;
    }

    bool sendWS(struct WsConn* ws, int& bufferedAmount);
};

struct ChunkFingerprintMacUpdate
{
    m_off_t pos{0};
    chunkmac_map macs;

    ChunkFingerprintMacUpdate() = default;

    explicit ChunkFingerprintMacUpdate(const m_off_t p):
        pos(p)
    {}

    ChunkFingerprintMacUpdate(const m_off_t p, chunkmac_map&& m):
        pos(p),
        macs(std::move(m))
    {}

    // Defined out-of-line in wsupload.cpp because the body calls
    // WsUploadFile::queueConfirmedChunkMacs which requires the full
    // WsUploadFile definition (kept in src/transfer/ws/wsupload.cpp).
    void apply(const m_off_t confirmedPos, WsUploadFile& file);
};

// ---------- WebSocket connection (per thread) ----------
struct WsConn
{
    // The connection's libcurl handles (ws_curl_handles.h). `curl` is the easy handle the
    // send/receive path uses; `curlm` is the multi handle that drove its handshake and that it
    // must stay added to. Both are written only by adoptCurl()/destroyCurl(): nothing else in
    // the engine reads `curlm`.
    CURL* curl{nullptr};
    CURLM* curlm{nullptr};
    int bufferedAmount{0};

    // Take ownership of a completed handshake's handle pair. The caller has already
    // synchronised the hand-over (a return value on the parallel path, the Baton mutex on the
    // serial path), so from here on this worker thread is the pair's only user.
    void adoptCurl(WsCurlHandles&& h) noexcept
    {
        assert(!curl && !curlm && "WsConn::adoptCurl: destroyCurl() must run before a reconnect");
        curl = h.easy;
        curlm = h.multi;
        h = WsCurlHandles{};
    }

    // The only place a WsConn releases its libcurl handles (~WsConn and the reconnect path in
    // connectWS). Order and non-blocking guarantees: destroyWsCurlHandles().
    void destroyCurl() noexcept
    {
        WsCurlHandles h{curl, curlm};
        curl = nullptr;
        curlm = nullptr;
        destroyWsCurlHandles(h);
    }

#ifndef NDEBUG
    // SDK-5360 followup1 TSAN family F07. Every counter below is written by the OWNING pool
    // worker from curlRecv()/curlSend()/WsBuf::sendWS -- i.e. with uploadMutex RELEASED
    // (ScopedUnlock around the blocking cURL calls) -- while
    // WsPool::addWsUploadStatsForTesting reads them from the engine run thread UNDER
    // uploadMutex. The lock orders nothing here, so every plain read/write was a data race.
    // Made std::atomic with RELAXED ordering throughout: these are pure telemetry values,
    // never synchronisation signals, so relaxed adds no barrier on x86/ARM64 -- the same
    // discipline already applied to readyState / mForceReconnect / mLastInboundFrameDs /
    // mLastSendProgressDs / mBackpressured. Each counter has exactly ONE writer thread (the
    // conn's own worker), so a plain load/compare/store high-water update is race-free even
    // though it is not a single atomic read-modify-write.
    //
    // Send-side counters (per-connection). Aggregated to the pool
    // by WsPool::addWsUploadStatsForTesting.
    std::atomic<std::uint64_t> mCurlAgainSendCount{0};
    std::atomic<std::uint64_t> mCurlAgainRecvCount{0};
    // E-3: Σ bytes curl_ws_send accepted on this connection (incremented in
    // WsBuf::sendWS on the CURLE_OK branch). Surfaced via WsUploadStatsForTesting
    // so a deterministic force-close test can measure whole-chunk re-send waste.
    std::atomic<std::uint64_t> mTotalCurlWsSendAcceptedBytes{0};
    // # closeWS() calls that ran while a buffer held a live partial frame (fix #6).
    std::atomic<std::uint64_t> mPartialFrameTornDownCount{0};
    std::atomic<int> mBufferedAmountHighWater{0};
    std::atomic<unsigned> mChunksInFlightHighWater{0};
    // Throttle-recovery telemetry (per-connection). Set on event=6 receipt,
    // sampled on event=1 chunk-ack to compute pause-to-first-ack latency.
    std::atomic<dstime> mPauseStartedAtMs{0};
    std::atomic<std::uint64_t> mThrottleRecoveryAckSamples{0};
    std::atomic<std::uint64_t> mThrottleRecoveryAckTotalMs{0};
    std::atomic<std::uint64_t> mThrottleRecoveryAckMaxMs{0};
#endif

    enum class ReadyState : std::uint8_t
    {
        CONNECTING,
        OPEN,
        CLOSING,
        CLOSED
    };
    // Writes happen on the pool worker thread inside connectWS()/closeWS() which run
    // under ScopedUnlock (uploadMutex released during the blocking handshake/close).
    // Cross-thread reads happen on the engine run thread under uploadMutex
    // (countOpenConnectionsLocked, sendChunk). Used as a value, not a synchronisation
    // signal: relaxed atomic suffices and adds zero hot-path overhead on x86/ARM64.
    std::atomic<ReadyState> readyState{ReadyState::CLOSED};

    WsBuf mBufs[2];
    char mCurBuf{0};
    bool mClosing{false};
    // Deferred-close flag: set by onmessage() when it detects an invalid inbound
    // frame (TooShort/BadCrc) so that curlRecv() can finish draining libcurl's
    // recv pipeline before tearing the socket down. Prevents ACK frames already
    // in the recv queue from being silently dropped on reconnect.
    bool mPendingClose{false};

    // Ack-stall watchdog (SDK-5360 fu8 Session 6), two atomic fields:
    //  - mLastInboundFrameDs: TRUE server-liveness stamp for THIS connection, set on
    //    onopen() (baseline so a just-opened conn is not instantly flagged) and on every
    //    validated inbound server frame in onmessage(). Distinct from the pool-level
    //    mLastActive (which our OWN chunk-prep sends bump, so it cannot detect a conn we
    //    keep writing to that never acks) and from the pool-level mLastServerResponse
    //    (which bumpAllPools resets on every refresh and is per-pool, not per-conn).
    //    Read by WsPoolMgr::checkPools; atomic because onopen() runs with uploadMutex
    //    RELEASED (ScopedUnlock around the blocking handshake). Relaxed = value, not a
    //    sync signal (same discipline as readyState).
    //  - mForceReconnect: cross-thread force-close request. Set by checkPools when the
    //    ack-stall window elapses; honoured by the owning pool-worker in its loop next to
    //    the disconnectEpoch check (ScopedUnlock -> closeWS -> onclose ->
    //    retryChunksOnTheWireLocked requeues un-acked chunks). Mirrors disconnectEpoch.
    std::atomic<dstime> mLastInboundFrameDs{0};
    // Ack-stall watchdog progress-guard (fu8 S6): per-conn "last SEND progress" stamp — set on
    // onopen() (baseline) and whenever WsBuf::sendWS gets curl_ws_send to ACCEPT bytes (data is
    // still flowing OUT). The watchdog fires only when BOTH mLastInboundFrameDs (no server acks)
    // AND this (no bytes going out) are stale past the window — so a legitimately SLOW conn
    // (rate-limited via setmaxuploadspeed, or low-bandwidth) that is still sending is NOT
    // force-reconnected (it keeps stamping this), while a genuinely HUNG conn (server silent AND
    // send buffer wedged) trips both. Prevents the over-fire that regressed
    // RepeatedPauseResumeMixedPools + the 240x loss20 over-fire. Atomic (onopen runs with
    // uploadMutex released), relaxed = value not a sync signal.
    std::atomic<dstime> mLastSendProgressDs{0};
    std::atomic<bool> mForceReconnect{false};
    // SDK-6775 connection stamps, relaxed values like the two above:
    //  - mOpenedDs: when the connection last reached OPEN (worker, onopen);
    //  - mOpenSeq: the pool's open sequence (WsPool::mConnOpenSeq) taken at that onopen;
    //  - mSendEnteredDs / mSendEnteredBytes: set while the worker is inside curlSend (0 outside),
    //    with the bytes of the frame it entered with; checkPools logs a send that stays blocked;
    //  - mForceReconnectSetDs: when mForceReconnect was set; the worker zeroes it with the flag
    //    once it has acted on it (both under uploadMutex).
    std::atomic<dstime> mOpenedDs{0};
    std::atomic<std::uint64_t> mOpenSeq{0};
    std::atomic<dstime> mSendEnteredDs{0};
    std::atomic<std::uint32_t> mSendEnteredBytes{0};
    std::atomic<dstime> mForceReconnectSetDs{0};

    // SDK-6775: a force-reconnect request pending on this connection while it is OPEN. The one
    // reading of "pending" for the unhonoured-fire release and the admission bar (uploadMutex).
    bool forceReconnectPendingWhileOpen() const noexcept
    {
        return readyState.load(std::memory_order_relaxed) == ReadyState::OPEN &&
               mForceReconnect.load(std::memory_order_relaxed);
    }

    // Manager thread only (checkPools, uploadMutex): the send-blocked thresholds already logged
    // for the send that started at mSendBlockedLoggedFor.
    std::uint8_t mSendBlockedLoggedMask{0};
    dstime mSendBlockedLoggedFor{0};
#ifndef NDEBUG // == MEGASDK_DEBUG_TEST_HOOKS_ENABLED (testhooks.h)
    // SDK-6775: local TCP port of the current handshake (CURLINFO_LOCAL_PORT at onopen; the
    // worker writes it, E1 reads it under uploadMutex).
    std::atomic<std::uint16_t> mLocalPortForTesting{0};
#endif

    // Goodput-saturation gate (SDK-5360, amendment A): per-conn send-buffer backpressure
    // signal. The pool WORKER stores it (relaxed): true at the !haveSpace() check point
    // (ws_pool.cpp), false when haveSpace()==true, on the server-throttle continue branch,
    // and on close (WsConn::resetBufferedSendState). WsPoolMgr::checkPools READS it
    // cross-thread (WsPool::allOpenConnsBackpressuredLocked) to evaluate the ramp's WIDEN
    // predicate. ATOMIC (HR23) BECAUSE the bufferedAmount / mBufs[].mDataLen that haveSpace()
    // reflects are mutated inside WsBuf::sendWS() under ScopedUnlock (uploadMutex RELEASED) --
    // a raw haveSpace() read from checkPools would be a NEW v2-surface race on those fields.
    // Same relaxed-atomic value-not-sync-signal discipline as mForceReconnect /
    // mLastInboundFrameDs / mLastSendProgressDs (all made atomic for the same reason).
    std::atomic<bool> mBackpressured{false};

    // server response (small frames)
    char mInBuf[64];
    int mInPos{0};

    WsPool* mPool{nullptr};
    std::unordered_set<WsConn*>::iterator mConns_it;

    // in-flight chunk log (for resends on drop)
    std::vector<std::pair<WsChunk, ChunkFingerprintMacUpdate>> mChunksInFlight;

    // SDK-5360 (macos_9808 followup2): filenos whose FINAL data THIS connection delivered
    // (opcode-7 FinalDataIngested, or an opcode-1 ack that brought bytesConfirmed up to size)
    // and whose one-shot opcode-4 completion frame has NOT arrived yet. A chunk leaves
    // mChunksInFlight on its ack, but the completion is a separate, later frame, so
    // mChunksInFlight.empty() alone is not a safe-to-close predicate for a connection.
    // Maintained under uploadMutex only: appended in WsConn::onmessage, cleared per-file by
    // WsPool::applyInFlightLocked / purgeFileLocked, cleared wholesale by
    // retryChunksOnTheWireLocked (the connection is closing). Consumed by the
    // drain-before-exit phase in WsPool::poolWorkerThread.
    std::vector<std::uint32_t> mCompletionOwed;

    explicit WsConn(WsPool* pool);
    ~WsConn();

    bool connectWS();
    void closeWS(WsCloseReason reason = WsCloseReason::Other);

    void curlSend();
    void curlRecv();

    void onopen();
    void onclose();
    void onmessage(const char* msg, int len);
    void resetBufferedSendState() noexcept;

    // Helpers used by onmessage(). Caller must hold mPool->mImpl->uploadMutex.
    // Purge in-flight/resend state for fileno, mark uf as failed, and dispatch
    // the onFail callback. Control-flow (return/break) stays at the call site.
    void failFileLocked(WsUploadFile* uf,
                        std::uint32_t fileno,
                        FailReason reason,
                        int apierr,
                        m_off_t aux,
                        UploadEngine::FailureDisposition disp);

    // Returns true if the server-confirmed byte count exceeds the file size.
    // When true, failFileLocked() has already been invoked with StateLost / API_EINTERNAL
    // and the caller MUST break out of the switch arm. The fileno is read from
    // uf->fileno() so callers do not need to re-pass it.
    bool handleBytesConfirmedOverflow(WsUploadFile* uf);

    bool haveSpace() const
    {
        return !bufferedAmount || !mBufs[0].mDataLen || !mBufs[1].mDataLen;
    }

    bool readyForData() const
    {
        return !mClosing;
    }

    void senddata(const int buf, const char* data, const int len)
    {
        WSUPLOAD_TRACE << "[WsConn::senddata] BEGIN [buf=" << buf << "] [data=" << (void*)data
                  << "] [len=" << len << "] [bufferedAmount=" << bufferedAmount
                  << "] [this = " << this << "]";
        mBufs[buf].add(data, len);
        bufferedAmount += len;
#ifndef NDEBUG
        // Track per-conn buffered-bytes high-water. Single writer (this conn's worker), so the
        // load/compare/store pair needs no RMW; relaxed because it is a value, not a signal.
        if (bufferedAmount > mBufferedAmountHighWater.load(std::memory_order_relaxed))
            mBufferedAmountHighWater.store(bufferedAmount, std::memory_order_relaxed);
#endif
        WSUPLOAD_TRACE << "[WsConn::senddata] END [bufferedAmount=" << bufferedAmount
                  << "] [this = " << this << "]";
    }

    void sendChunkData(std::uint32_t fileno, m_off_t pos, const char* data, int len);
};

struct WsPoolThread
{
    std::thread t;
    // atomic (S12): the Cluster-E sliced backoff sleep polls `terminate` with the engine
    // lock released; every other reader/writer holds the lock, so a plain bool raced
    // (caught by the S12 TSAN battery — WsPool::checkThreads vs poolWorkerThread).
    std::atomic<bool> terminate{false};
    bool terminated{false};
    // SDK-5360 (macos_9808 followup2): set by WsPool::checkThreads under uploadMutex when the
    // shed was requested by the Distress clamp, and read by the OWNING worker under uploadMutex
    // once its main loop has ended. A plain bool is correct here -- unlike `terminate`, which
    // the sliced backoff sleep polls with the lock released, this flag has no lock-free reader.
    bool drainBeforeExit{false};

    explicit WsPoolThread(WsPool* pool); // defined after WsPool

    void join()
    {
        if (!t.joinable())
            return;
        if (t.get_id() == std::this_thread::get_id())
        {
            LOG_warn << "[WsPoolThread::join] refusing to join self; detaching [this = " << this
                     << "]";
            t.detach();
            return;
        }
        t.join();
    }

    ~WsPoolThread()
    {
        WSUPLOAD_TRACE << "[WsPoolThread::~WsPoolThread] BEGIN -> t.join() [this = " << this << "]";
        join();
        WSUPLOAD_TRACE << "[WsPoolThread::~WsPoolThread] END [this = " << this << "]";
    }
};

// ---------- Pool per size class ----------
struct WsPool
{
    static constexpr dstime CONNRETRYINTERVAL = secondsToDs(5);
    // Ceiling for the capped-exponential reconnect backoff (fix #3). The flat
    // CONNRETRYINTERVAL is the base; it doubles per consecutive failure up to this
    // cap, with jitter, so N workers do not retry in lockstep (root_cause.md S3c).
    static constexpr dstime CONNRETRYMAXINTERVAL = secondsToDs(30);
    // (fu8 S8, ticket #18: the never-enforced UPLOADTIMEOUT=180s constant was retired --
    // S7 Goal 1 proved it defined-but-dead; ACKSTALLTIMEOUT (45s, enforced) is its
    // functional successor for the hung-transfer intent.)
    // Sustained-handshake-failure escalation window (fix #4b): a pure-handshake-failure
    // loop surfaces onFail in <=60s.
    static constexpr dstime HANDSHAKEFAILTIMEOUT = secondsToDs(60);
    // Ack-stall watchdog window (SDK-5360 fu8 Session 6). An OPEN connection that still
    // holds in-flight chunks but has received NO inbound server frame for longer than this
    // is treated as silently hung (slow/lossy link, server silent, no TCP drop) and is
    // force-reconnected by WsPoolMgr::checkPools (see WsConn::mLastInboundFrameDs +
    // mForceReconnect). Chosen at 45s: > SERVERTIMEOUT (20s, so the existing pool-refresh
    // trigger fires first on the normal path) and < HANDSHAKEFAILTIMEOUT (60s), so a
    // genuinely-hung chunk recovers well before the 180s the retired UPLOADTIMEOUT
    // nominally implied but never enforced. Runtime-overridable (ms) via MEGA_WS_ACKSTALL_TIMEOUT_MS
    // through UploadEngine::Impl::ackStallTimeoutDs(); gated by MEGA_WS_ACKSTALL_WATCHDOG.
    static constexpr dstime ACKSTALLTIMEOUT = secondsToDs(45);
    // Tail-completion watchdog window (SDK-5360 fu8 Session 9). A file whose bytes are fully
    // server-confirmed but whose completion frame (upload token) never arrived sits bound to
    // its pool with zero in-flight chunks forever: the ack-stall guard cannot see it
    // (mChunksInFlight empty) and nothing re-sends (S9 evidence: pool files=1 inflight=0
    // resend=0, confirmedBytes frozen 55 min after a transient endpoint handshake outage;
    // completion frames are one-shot, so a lost frame is unrecoverable in-place). After this
    // window of persistence WsPoolMgr::checkPools fails the file for retry through the same
    // recovery the sustained-handshake escalation uses. 60s: well above any legitimate
    // completion-delivery latency (same order as HANDSHAKEFAILTIMEOUT), well below the
    // 600s-class harness/user visibility horizon. Runtime-overridable (ms) via
    // MEGA_WS_TAIL_COMPLETION_TIMEOUT_MS through UploadEngine::Impl::tailCompletionTimeoutDs().
    static constexpr dstime TAILCOMPLETIONTIMEOUT = secondsToDs(60);
    // Max workers allowed to be handshaking at once, per pool (fix #2, de-convoy
    // Design C's C1). 2 keeps a warm spare in flight (a single slow handshake cannot
    // stall the pool) while bounding the client-thread handshake FIFO convoy to O(1)
    // instead of O(mNumberOfConnections) (root_cause.md S3b).
    static constexpr int COLDSTART_HANDSHAKE_CONNS = 2;
    // Single-small-file cold-start: when the entire eligible workload of a cold pool is
    // ONE file no larger than this ceiling, coldStartHandshakeCapLocked() narrows the
    // cold-start cap to 1 (smallfile_investigation.md candidate 3c). A single small file's
    // escalating frames drain on ONE connection (ack-RTT-bound, not bandwidth-bound), so a
    // 2nd cold handshake costs client-thread time + ~3 MiB (one WsConn double-buffer +
    // tlsBuf) with zero throughput gain. 4 MiB is the documented QaExact size (4*kMiB =
    // 32*SEGSIZE) and the largest single file that is ack-RTT-bound on a fast link; files
    // ABOVE it pipeline across connections and keep the warm spare (cap stays 2). The cap
    // is RE-EVALUATED at the gate each loop pass, so the instant a 2nd file queues OR any
    // in-flight/resend appears (incl. the first dropped frame under loss) it reverts to
    // COLDSTART_HANDSHAKE_CONNS — fix #2's de-convoy and the >=20%-loss S3 convoy stay
    // closed. kMiB is int; widen to m_off_t so the <= against WsUploadFile::size() (m_off_t)
    // is signed-to-signed (no -Wsign-conversion).
    static constexpr m_off_t kSingleConnFileSizeCeiling = 4 * static_cast<m_off_t>(kMiB);
    // Loss-gated connection-count bump (lossBoostedConnLimitLocked). When a LONE small
    // file (same single-isolated-small-file detection coldStartHandshakeCapLocked uses)
    // has observed loss (WsPool::mLossObserved sticky), its connection target is widened
    // toward this value so the straggler uploads on ~8 flows like develop does under loss
    // (bench: c1=379s -> c4=198s). INVERSE of the cold-start cap (which NARROWS a clean
    // lone small file to 1 conn). Scoped to the lone small file so datasets (many
    // files/pools, eligibleCount>1) are NOT boosted: boosting every pool to 8 under loss
    // would explode RSS with no benefit (datasets already win at the default conn count).
    static constexpr unsigned char kLossBoostedConnLimit = 8;
    // Loss-gated DATASET connection-count bump (A24, SDK-5360 fu8 Session 5). The COMPLEMENT
    // of the lone-small-file boost above: when a pool carries a DATASET (eligibleCount >= 2,
    // or a lone file above kSingleConnFileSizeCeiling) AND has observed loss, its connection
    // target is widened toward this value so the dataset uploads on more independent TCP flows
    // (root cause = FLOW count, GOAL3_ROOTCAUSE_VERDICT_v2). Gated on MEGA_WS_DATASET_CONN_BUMP
    // (mDatasetConnBump), which is ANDed with the master MEGA_WS_LOSS_RECOVERY. On a clean
    // network mLossObserved is false so the boost helper returns the default limit and the
    // scale-up is byte-identical to the no-bump path. The runtime numeric override
    // MEGA_WS_DATASET_CONN_LIMIT (mDatasetConnLimitOverride, default 0 = use this constant)
    // lets the Queue-B proof bench sweep K on ONE binary. Ship default K=24 (CP1: final K
    // chosen at CP2 from paired bench data).
    // CP2 DECISION (2026-07-02, user): SHIP K=32 -- the Pareto knee from Queue-B paired n=5:
    // 76% of develop throughput @loss5 (3.3x the 8-conn floor) at RSS PARITY (-0.6% vs develop,
    // passes strict HR54). K=24 was RSS-safer but only 62%; K=36 reached 85% but +6.7% RSS
    // (broke strict HR54). The effective in-flight peak is ~30 (a -2 ramp cap), which is exactly
    // the measured K32 arm. Numeric override MEGA_WS_DATASET_CONN_LIMIT retained for testing.
    // DEVICE-CLASS NOTE (ledger N9): widening to K worker threads is desktop-focused; on 32-bit
    // armeabi-v7a (mobile base PUT=3) it risks address-space pressure. Mobile is documented
    // out-of-scope for this session (host app can set MEGA_WS_DATASET_CONN_BUMP=0); follow-up
    // ticket auto-gates it off / lowers K on mobile base==3.
    static constexpr unsigned char kLossBoostedDatasetConnLimit = 32;
    // Global concurrency ceiling FLOOR for dataset-boosted pools (cross-pool RSS bound), applied
    // across pools in WsPoolMgr::checkPools using each pool's LIVE mNumberOfConnections
    // (cross-tick correct). The EFFECTIVE ceiling is max(this, lossBoostedDatasetConnLimit()) --
    // see UploadEngine::Impl::lossBoostedGlobalConnCeiling -- so at the ship default K=32 the
    // effective ceiling is 32: a single dominant pool can reach K, while several concurrent
    // size-class pools SHARE the K-conn budget rather than each reaching K (bounds total RSS to
    // ~K conns). This 28 floor only binds when a smaller K is configured. Empirically (Queue-B)
    // the ship K=32 arm settled at ~30 in-flight / ~101 MB = develop RSS parity.
    static constexpr unsigned char kLossBoostedGlobalConnCeiling = 28;
    static constexpr dstime HAVE_SPACE_RETRY_DS = 1;
    static constexpr dstime READY_FOR_DATA_RETRY_DS = 1;
    static constexpr dstime BACKLOG_EMPTY_RETRY_DS = 2;

    UploadEngine::Impl* mImpl{nullptr};

    std::unordered_set<WsConn*> mConns;
    std::vector<WsChunk> mToResend;

    std::vector<std::unique_ptr<WsPoolThread>> mActiveThreads, mExitingThreads;

    int mNumPoolFiles{0};
    WsUploadFile* mUploadingFile{nullptr};
    std::uint32_t mUFTQversion{0};
    bool mPreflightPending{false};

    dstime mPoolCreationTime{SteadyTime::ds()};
    std::string mUrl;

    m_off_t mMinFileSize{0}, mMaxFileSize{0};
    int mNumChunksInFlight{0};
    // Cold-start handshake gate (fix #2, root_cause.md S3b). Number of THIS pool's
    // workers currently inside a first/reconnect connectWS(). Capped at
    // COLDSTART_HANDSHAKE_CONNS so N workers do not stampede the single client-thread
    // handshake FIFO at once. Written only on the worker thread under
    // mImpl->uploadMutex (same discipline as mNumChunksInFlight).
    int mConnectingCount{0};

    // Per-pool sticky loss flag (loss-gated connection-count bump). Set true at the two
    // runtime loss/requeue sites (WsPool::retryChunksOnTheWireLocked + retryChunkLocked,
    // ws_pool.cpp): chunks
    // only land in mToResend on a connection drop or a server-rejected frame, so this
    // is the authoritative runtime loss signal for this pool. Consumed by
    // lossBoostedConnLimitLocked()'s LONE-SMALL-FILE path only (the DATASET conn-bump is
    // unconditional and does NOT read this -- the WS engine cannot see sub-connection packet
    // loss, so a loss-gated dataset bump would never engage; see ws_pool.cpp). NEVER reset for
    // the pool's lifetime (shipped behavior). On a clean network it stays false, so the
    // lone-small boost returns the default limit. Written only on the worker thread under
    // mImpl->uploadMutex (same discipline as mNumChunksInFlight).
    bool mLossObserved{false};

    // Sticky dataset latch (SDK-5360 fu8 S8): true once this pool has EVER carried >= 2 bound
    // files, cleared only when the pool fully drains (see increase/decreaseNumPoolFiles). Read
    // by lossBoostedConnLimitLocked so the dataset conn-ceiling stays armed while the client
    // dispatcher trickle-feeds the dataset (mNumPoolFiles flaps 1<->2 on slow links, and the
    // goodput-gate controller needs a STABLE ceiling to run its windows against). uploadMutex-
    // guarded like mNumPoolFiles (HR23: plain field, engine/worker threads under the lock).
    bool mDatasetSeen{false};

    dstime mLastActive{0};
    // S16 Lever C (env MEGA_WS_BUDGET_ASK_STAMP, default OFF): when armed, a budget DENIAL
    // stamps this instead of mLastActive, so the two mLastActive consumers in checkPools
    // split honestly: the SERVERTIMEOUT refresh treats max(mLastActive, mLastBudgetAskDs)
    // as activity (an actively-asking pool is alive — no refresh churn), while the
    // POOLCONNKEEPALIVE 1-conn trim sees the pool's TRUE traffic idleness and becomes
    // reachable for budget-starved pools (fewer stale spare conns to burn grants on).
    // Lever OFF: never written (stays 0), max() == mLastActive, byte-identical behavior.
    dstime mLastBudgetAskDs{0};
    // SDK-6775: when the pool's current stretch of active send work (hasActiveSendWorkLocked)
    // began, 0 = none; checkPools, under uploadMutex. Work that resumes after a pause does not
    // count as silent for the time it was paused.
    dstime mActiveSendWorkSinceDs{0};
    dstime mLastServerResponse{0};
    dstime mPausedByServerUntil{0};

    // S13 round-3 (Cluster G): resend-stall watchdog clocks (WsPoolMgr::checkPools).
    // S15 round-1: armed while the pool has zero in-flight, is not server-throttled,
    // and EITHER holds unpaused-owner resend entries OR has an unpaused sendable file
    // with frozen confirms (the fifth wedge class — win_9741 froze 42 s with
    // resend=0 and no detector had a hook on that state). Reset ONLY at sendChunk's
    // wire-accept (pop-time reset hid pre-wire requeue livelocks) or on confirm
    // advance. uploadMutex-guarded.
    dstime mResendStallSinceDs{0};
    bool mResendStallReprimed{false};
    // S15 round-1 (Cluster G): last time ANY owner's bytes were server-confirmed on
    // this pool. Set at both WsConn::onmessage ack sites under uploadMutex,
    // deliberately NOT gated on mDatasetConnGate (unlike mConfirmedBytesTotal) — it is
    // the watchdog's progress source, not gate telemetry.
    dstime mLastConfirmAdvanceDs{0};

    unsigned char mNumberOfConnections{3};
    bool mRetiring{false};
    bool mPinned{false};

    // SDK-6775: the open sequence of this pool's connections; each WsConn::onopen takes the next
    // value. Never reset. It orders connection opens against silent-stall episodes.
    std::atomic<std::uint64_t> mConnOpenSeq{0};
    // SDK-6775, checkPools under uploadMutex: this pass's OPEN connections with chunks in flight
    // (the pool's per-connection share of the engine rate).
    unsigned mConnsSendingInPass{0};
    // SDK-6775, worker under uploadMutex: pinned fires found void at their honour (cumulative).
    std::uint64_t mHonourVoids{0};

    // SDK-6775, under uploadMutex: the stall state of a pinned pool; the bytes the server
    // confirmed on this pool (both ack sites, never gated); since when a pinned pool has had no
    // live reference (0 = it has one); and the log identity of mUrl (wsUrlHash8, kept in step
    // with mUrl, which only changes while the pool has no connection or thread).
    PinnedStallState mPinStall;
    std::uint64_t mCreditBytes{0};
    dstime mNoReferenceSinceDs{0};
    std::string mUrlHash;
    // mCreditBytes when the admission pass last stamped this pinned pool's URL as used.
    std::uint64_t mUrlUseCreditBytes{0};

    // ===== Goodput-saturation gate (SDK-5360) =====
    // ALL fields below are touched ONLY under mImpl->uploadMutex: mConfirmedBytesTotal is
    // incremented in WsConn::onmessage (which holds uploadMutex at the ack sites), and the
    // controller state is read+written in WsPoolMgr::checkPools (also under uploadMutex). So
    // they are PLAIN (non-atomic) -- HR23. (Contrast WsConn::mBackpressured, which IS atomic
    // BECAUSE the worker writes it with uploadMutex RELEASED.)
    //
    // Aggregate server-confirmed bytes for THIS pool (monotonic goodput source). Incremented
    // by the newly-acked byte count at each server chunk-ack in WsConn::onmessage. The
    // controller samples its delta over a ~1s window to measure aggregate goodput -- the
    // clean-vs-loss discriminator (a clean bandwidth-limited link does not gain goodput when a
    // flow is added; a loss-limited one does, because each flow is an independent cwnd).
    std::uint64_t mConfirmedBytesTotal{0};
    // Controller state (QCT-K, SDK-5360 fu8 S8). The sampling window is now STRICTLY uniform
    // (mGateNextAdjustDs is always now+W), so probe backoff no longer stretches the window and
    // never collides with the 12-window stale reseed — the sampler, trim debounce and staleness
    // all stay well-defined during a long backoff (the FLAW-2 decoupling). See
    // WsPool::runGoodputGateLocked for the per-window decision procedure.
    dstime mGateLastSampleDs{0};            // anchor time of the current goodput window
    std::uint64_t mGateLastSampleBytes{0};  // mConfirmedBytesTotal at mGateLastSampleDs
    double mGateGoodputBeforeIncrease{0.0}; // baseline goodput (bytes/s) at the probe's start level
    bool mGateProbing{false};               // true while a +step probe is being measured
    dstime mGateNextAdjustDs{0};            // once-per-window pacing: earliest ds to act (always +W)
    // QCT-K additions. Per-tick sticky quorum sampling fixes both halves of the L1/L3 root cause
    // (100 %-of-conns + single-instant sampling); knee memory + exponential backoff fix the L2
    // clean-link up-ratchet; halving trim (independent of backoff) returns capacity after a loss
    // episode (S7 parked at peak forever). uint8_t counters are ample: engage/probe/trim windows
    // are small single-digit-to-tens debounces (see the knob ranges in wsupload_engine.h).
    std::uint8_t mGateBpTicks{0};            // checkPools ticks sampled this window (saturating)
    std::uint8_t mGateBpQuorumTicks{0};      // ticks this window with >= quorumPct of open conns bp
    std::uint8_t mGateEngageStreak{0};       // consecutive quorum-true windows at base (engage debounce)
    std::uint8_t mGateFailedProbes{0};       // consecutive failed probes -> backoff exponent (saturating)
    std::uint8_t mGateNoBpWindows{0};        // consecutive quorum-false windows above base (trim debounce)
    dstime mGateProbeBackoffUntilDs{0};      // WIDEN probes inhibited until this time (exponential)
    dstime mGateProbeStartDs{0};             // probe measurement anchor (time)
    std::uint64_t mGateProbeStartBytes{0};   // probe measurement anchor (confirmed bytes)
    // Evidence counters (amendment A1): server acks land in WHOLE-CHUNK lumps, so at low
    // bandwidth a 1-2 s window sees 0-2 confirm EVENTS and the goodput rate is mostly sampling
    // noise (the S8 cleanNet8m smoke measured eleven 0-B/s windows at a constant-throughput cap
    // and probes chain-confirming against zero baselines). The judge therefore requires a
    // minimum EVENT count (mGateMinEvents), auto-extending the probe horizon on slow links.
    std::uint32_t mGateAckEvents{0};         // ++ at both server-confirm arms (ws_conn.cpp)
    std::uint32_t mGateLastSampleEvents{0};  // window anchor (events)
    std::uint32_t mGateProbeStartEvents{0};  // probe anchor (events)
    // Level-session baseline anchors (amendment A1c): the gain judge's BASELINE must obey the
    // same evidence discipline as the probe. A single-window baseline on a slow link is lump-
    // noisy in BOTH directions -- a window catching one 1-MiB chunk reads ~3.5x the true rate,
    // and an honest probe average can then never clear baseline x1.05 (smoke 3: loss5Net4m
    // probes failed forever against inflated baselines; smoke 1: zero baselines confirmed
    // vacuously). Anchors reset whenever the controller changes the conn level (and at
    // SEED/stale); the baseline is the average since the level was entered.
    dstime mGateLevelStartDs{0};
    std::uint64_t mGateLevelStartBytes{0};
    std::uint32_t mGateLevelStartEvents{0};
    // Geometric chain step (amendment A2): the evidence floor paces each probe at
    // time-to-minEvents, which on a slow lossy link is minutes -- a +1-per-probe climb would
    // give back the fast-engage win. Each CONFIRMED probe doubles the next chained step
    // (1,2,4,8; clamped to headroom and kGateChainStepCap); any failure/trim/disengage resets
    // to the base step. Caps never grow it (the first probe fails its evidence-judged gain
    // there), so the L2 safety is untouched while lossy links climb in a few judged probes.
    std::uint8_t mGateChainStep{0};          // 0 = base step (impl.mGateStep)
    // Probe context for the scaled gain bar (amendment A3): adding `step` conns to N can
    // ideally gain step/N of aggregate goodput, so a FLAT +5% bar is unreachable past N~20
    // and coin-flip at N~14 under loss variance -- the uncapped-loss round parked at ~14 conns
    // in a retreat/backoff sawtooth (2613 backoff windows) at ~52-59% of the K32/v1 throughput.
    // The bar becomes min(GAIN_PCT, half-of-ideal), floored at 1% (see runGoodputGateLocked).
    std::uint8_t mGateProbeFromConns{0};     // conn level the probe stepped FROM
    std::uint8_t mGateProbeStep{0};          // conns the probe added
    double mGateBestGoodput{0.0};            // knee memory: best confirmed probe-avg goodput since engage
    std::uint8_t mGateBestConns{0};          // conns at mGateBestGoodput (failed-probe retreat target; 0=unset)
    dstime mGateTelemetryNextDs{0};          // [WsConnTelemetry] pacing (emitted on BOTH gate states)

    // Release-safe throttle counters consumed by the bench framework
    // (`tests/integration/bench_framework/BenchReportWriter.cpp`). Incremented
    // with `memory_order_relaxed` on the WS hot path (see ws_conn.cpp,
    // `case WsApiServerEvent::Throttle`). Independent from the DEBUG-only
    // `mThrottleEventCodeCounts`/`mThrottleEvent*` histogram below: those are
    // unbounded accumulators used by `getWsUploadStatsForTesting`; these are
    // *resettable* per-iter accumulators consumed by
    // `getAndResetBenchThrottleStats()`.
    std::atomic<std::int64_t> mBenchThrottleEvent6Count{0};
    std::atomic<std::int64_t> mBenchThrottleEvent6TotalMs{0};
    std::atomic<std::int64_t> mBenchThrottlePauseCount{0};
    std::atomic<std::int64_t> mBenchThrottlePauseTotalMs{0};
#ifndef NDEBUG
    // C-7 escalation-gate mirrors (SDK-5360 fu8 S12). The gate's retryCount /
    // firstConnectFailureDs live on each pool worker's stack; these mirrors are written
    // by the worker with the engine lock held (poolWorkerThread already holds it at every
    // write site) and copied out by getPoolStateForTesting under the same lock.
    // Last-writer-wins across workers — exact only with one worker per pool.
    int mGateRetryCountForTesting{0};
    std::uint64_t mGateNullCandidateStreakForTesting{0};
    std::uint64_t mGateEvaluationCountForTesting{0};
    unsigned mMaxConnectionsWithInFlightSeen{0};
    std::uint64_t mUploadingFileSinceMs{0};
    std::uint64_t mUploadingFileOccupiedMs{0};
    std::uint64_t mLastCompletedFileMs{0};
    std::uint64_t mLastFirstByteSentMs{0};
    std::uint64_t mLastAckToNextFirstByteSamples{0};
    std::uint64_t mLastAckToNextFirstByteTotalMs{0};
    std::uint64_t mLastAckToNextFirstByteMaxMs{0};
    std::uint64_t mLastCounterSampleMs{0};
    std::uint64_t mAllChunksInFlightBlockedMs{0};
    std::uint64_t mEligibleFileSampleCount{0};
    std::uint64_t mBlockedByInFlightSampleCount{0};
    std::uint64_t mIdleEligibleConnectionMs{0};
    std::uint64_t mIdleEligibleConnectionSampleCount{0};
    std::uint32_t mLastCompletedFileno{0};
    std::uint32_t mLastFirstByteSentFileno{0};

    // Send-side counters (per-pool aggregator for worker-thread events).
    std::uint64_t mHaveSpaceFalseIters{0};
    std::uint64_t mHaveSpaceFalseWaitMs{0};
    std::uint64_t mReadyForDataFalseIters{0};
    std::uint64_t mReadyForDataFalseWaitMs{0};
    std::uint64_t mThrottleSleepIters{0};
    std::uint64_t mThrottleSleepMs{0};
    std::uint64_t mBacklogEmptyIters{0};
    std::uint64_t mBacklogEmptyMs{0};
    std::uint64_t mChunkPrepTotalMs{0};
    std::uint64_t mChunkPrepMaxMs{0};
    std::uint64_t mChunkPrepN{0};

    // Server throttle telemetry (per-pool aggregator).
    std::uint64_t mThrottleEventCount{0};
    std::uint64_t mThrottleEventTotalDs{0};
    std::uint64_t mThrottleEventSumSqDs{0};
    std::uint64_t mThrottleEventMinDs{0};
    std::uint64_t mThrottleEventMaxDs{0};
    std::uint64_t mThrottleBucket0to1s{0};
    std::uint64_t mThrottleBucket1to5s{0};
    std::uint64_t mThrottleBucket5to30s{0};
    std::uint64_t mThrottleBucket30sPlus{0};
    std::uint64_t mThrottleEventCodeCounts[16]{};
    std::uint64_t mSimultaneousThrottledConnsMax{0};
    std::uint64_t mSimultaneousThrottledConnsSamples{0};
    std::uint64_t mSimultaneousThrottledConnsSum{0};
#endif

    explicit WsPool(std::pair<std::string, m_off_t> urlmaxsize,
                    m_off_t minsize,
                    UploadEngine::Impl* impl,
                    const unsigned char numConnections = 3):
        mImpl(impl),
        mPoolCreationTime(SteadyTime::ds()),
        mUrl(std::move(urlmaxsize.first)),
        mMinFileSize(minsize),
        mMaxFileSize(urlmaxsize.second),
        // Use SteadyTime::ds() directly so these inits do not depend on declaration
        // order with mPoolCreationTime (which currently precedes them, but that is
        // an invariant worth eliminating).
        mLastActive(SteadyTime::ds()),
        mLastServerResponse(SteadyTime::ds()),
        mNumberOfConnections(std::max<unsigned char>(1, numConnections)),
        mUrlHash(wsUrlHash8(mUrl))
    {
        WSUPLOAD_TRACE << "[WsPool] constructed [mMinFileSize=" << mMinFileSize
                  << " mMaxFileSize=" << mMaxFileSize << "] [this = " << this << "]";
        checkThreads();
    }

    void increaseNumPoolFiles()
    {
        mNumPoolFiles++;
        // Sticky dataset latch (SDK-5360 fu8 S8): the client dispatcher trickle-feeds a dataset
        // (it keeps only ~30 s x speed of transfers outstanding, megaclient.cpp
        // dispatchTransfers), so on a slow link mNumPoolFiles FLAPS 1<->2 while the dataset is
        // being fed file-by-file. An instantaneous >= 2 read therefore de-arms the dataset
        // ceiling between refills, which starves the goodput-gate controller (its windows stall
        // past the stale-reseed and the engage debounce never completes -- observed 0/3 in the
        // S8 gate integration test, and a plausible contributor to the S7 qaexact 4.6-min
        // engage delay at 1 Mbit). Once a pool has EVER held >= 2 files it IS a dataset pool
        // for its working lifetime; the latch clears when the pool fully drains (idle pools
        // retire/trim independently).
        if (mNumPoolFiles >= 2)
            mDatasetSeen = true;
    }

    void decreaseNumPoolFiles()
    {
        mNumPoolFiles--;
        if (mNumPoolFiles <= 0 && !mUploadingFile && !mNumChunksInFlight && mToResend.empty())
            mDatasetSeen = false;
    }

    // Clear mUploadingFile under uploadMutex. In Debug, also rolls up the
    // mUploadingFileOccupiedMs accumulator via assignUploadingFileLocked(nullptr);
    // in Release, this is a plain pointer reset.
    void clearUploadingFileLocked() noexcept
    {
#ifndef NDEBUG
        assignUploadingFileLocked(nullptr);
#else
        mUploadingFile = nullptr;
#endif
    }

    void poolWorkerThread(WsPoolThread* th);
    // drainShed (SDK-5360 macos_9808 followup2): stamp WsPoolThread::drainBeforeExit on every
    // worker this call sheds, so each one drains its own connection before the exit close. The
    // default keeps every pre-existing caller byte-identical.
    void checkThreads(bool drainShed = false);

    void setPoolNumConn(const unsigned char n, const bool drainShed = false)
    {
        mNumberOfConnections = n;
        checkThreads(drainShed);
    }

    // Release-safe twin of countOpenConnectionsLocked() (which is #ifndef NDEBUG and
    // so cannot be used in the shipped cold-start gate, fix #2). Early-exits on the
    // first OPEN connection. Caller must hold mImpl->uploadMutex.
    bool anyOpenConnLocked() const
    {
        for (const auto* c: mConns)
        {
            if (c && c->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                return true;
            }
        }
        return false;
    }

    // Goodput-saturation gate (SDK-5360): true iff the pool has >=1 OPEN connection AND EVERY
    // open connection is currently backpressured (send buffer full). Reads the per-conn atomic
    // mBackpressured (worker-written with uploadMutex RELEASED) + the atomic readyState, so it
    // is race-safe (HR23) even though checkPools calls it cross-thread. VACUOUSLY FALSE when
    // there are no open conns (never widen a dark pool). Caller must hold mImpl->uploadMutex
    // (mConns is stable then -- same discipline as anyOpenConnLocked / the ack-stall watchdog).
    bool allOpenConnsBackpressuredLocked() const
    {
        unsigned openCount = 0;
        for (const auto* c: mConns)
        {
            if (c && c->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                ++openCount;
                if (!c->mBackpressured.load(std::memory_order_relaxed))
                    return false;
            }
        }
        return openCount > 0;
    }

    // Goodput-saturation gate v2 (SDK-5360 QCT-K): count OPEN conns and, of those, how many are
    // currently backpressured (send buffer full), in one pass. The per-tick sticky-quorum sampler
    // in runGoodputGateLocked compares the ratio against the quorum-percent knob. Reads the SAME
    // two relaxed atomics (readyState + mBackpressured) as allOpenConnsBackpressuredLocked, so it
    // is HR23-identical and race-safe when checkPools calls it cross-thread. Caller must hold
    // mImpl->uploadMutex (mConns stable then).
    void countOpenAndBackpressuredLocked(unsigned& open, unsigned& bp) const
    {
        open = 0;
        bp = 0;
        for (const auto* c: mConns)
        {
            if (c && c->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                ++open;
                if (c->mBackpressured.load(std::memory_order_relaxed))
                    ++bp;
            }
        }
    }

    // Zero the transient QCT-K controller state (tick counters, debounce streaks, backoff, knee
    // memory) so a resumed pool re-measures from a clean slate. Shared by the SEED (first
    // observation) and STALE (idle-gap reseed) paths in runGoodputGateLocked. Does NOT touch the
    // sampling-window anchors (mGateLastSampleDs/Bytes/NextAdjustDs — the caller sets those) nor
    // mGateTelemetryNextDs (owned by checkPools). Plain fields, uploadMutex-guarded (HR23).
    void resetGateControllerStateLocked() noexcept
    {
        mGateProbing = false;
        mGateGoodputBeforeIncrease = 0.0;
        mGateBpTicks = 0;
        mGateBpQuorumTicks = 0;
        mGateEngageStreak = 0;
        mGateFailedProbes = 0;
        mGateNoBpWindows = 0;
        mGateProbeBackoffUntilDs = 0;
        mGateProbeStartDs = 0;
        mGateProbeStartBytes = 0;
        mGateLastSampleEvents = mGateAckEvents;
        mGateProbeStartEvents = mGateAckEvents;
        mGateLevelStartDs = 0;
        mGateLevelStartBytes = mConfirmedBytesTotal;
        mGateLevelStartEvents = mGateAckEvents;
        mGateChainStep = 0;
        mGateProbeFromConns = 0;
        mGateProbeStep = 0;
        mGateBestGoodput = 0.0;
        mGateBestConns = 0;
    }

    // Cold-start handshake cap, re-evaluated at the cold-start admission gate
    // (ws_pool.cpp) on every worker loop pass. Returns COLDSTART_HANDSHAKE_CONNS (2)
    // by default, NARROWING to 1 ONLY when the small-file cold-start optimisation is
    // enabled (mImpl->mSmallFileColdStart, env MEGA_WS_SMALLFILE_COLDSTART, independent
    // of MEGA_WS_LOSS_RECOVERY) AND this cold pool's entire eligible workload is a single
    // small file: exactly one queued-eligible file in fileList (bounded scan, NOT the
    // bind-too-late mNumPoolFiles), that file's actual size() <= kSingleConnFileSizeCeiling
    // (NOT the size-class ceiling mMaxFileSize), AND no in-flight/resend state
    // (mNumChunksInFlight == 0 && mToResend.empty()). The instant a 2nd file queues or any
    // in-flight/resend appears (incl. the first dropped frame under loss) the predicate
    // fails on the next pass and the cap reverts to 2, so fix #2's de-convoy and the
    // >=20%-loss S3 convoy stay closed. Pinned pools never narrow (they bypass the gate;
    // the short-circuit here is belt-and-suspenders). Caller must hold
    // mImpl->uploadMutex (reads mToResend / mNumChunksInFlight and scans Impl::fileList).
    // Body in src/transfer/ws/ws_pool.cpp.
    int coldStartHandshakeCapLocked() const;

    // Loss-gated connection-count bump (default ON via env MEGA_WS_LOSS_CONN_BUMP ->
    // mImpl->mLossConnBump). The INVERSE of coldStartHandshakeCapLocked: returns the
    // default impl.poolConnectionLimit() UNLESS this pool is a lone small file that has
    // observed loss, in which case it widens the connection target to
    // max(default, kLossBoostedConnLimit) so the straggler uploads on ~8 flows like
    // develop does under loss. The boost is gated on mLossObserved (sticky runtime loss
    // signal), the sub-knob mLossConnBump, !mPinned, AND the same single-isolated-small-
    // file detection coldStartHandshakeCapLocked uses (eligibleCount<=1 + actual size()
    // <= kSingleConnFileSizeCeiling) -- the eligibleCount<=1 + small-size gate is the
    // RSS-safety crux that keeps datasets (eligibleCount>1 per pool, or large pools) at
    // the default conn count. Unlike the cold-start cap this does NOT also require an
    // empty in-flight/resend set: under loss there IS resend activity, and mLossObserved
    // is the gate. On a clean network mLossObserved stays false so this returns the
    // default limit and the scale-up is byte-identical to the no-bump path. Caller must
    // hold mImpl->uploadMutex (scans Impl::fileList). Body in src/transfer/ws/ws_pool.cpp.
    unsigned char lossBoostedConnLimitLocked(const UploadEngine::Impl& impl) const;

    // Goodput-saturation gate v2 ramp controller (SDK-5360 QCT-K, fu8 S8). Called from
    // WsPoolMgr::checkPools (under uploadMutex) when MEGA_WS_DATASET_CONN_GATE is on AND the pool
    // either has an active boost OR is already parked above the base limit (so it can trim back
    // down — the FLAW-1 fix). `ceilingIn` is the (already global-ceiling-clamped) target, then
    // scaled in-gate by MEGA_WS_GATE_CEILING_MULT so the GATE=0 jump path stays byte-identical.
    // Engage keys ONLY on per-conn send-buffer backpressure QUORUM (sticky per-tick, ~2 Hz):
    // fast-engage from base after a short debounce, climb +STEP while a probe-horizon average
    // confirms >= GAIN_PCT goodput gain (chaining while pressure persists), retreat to the
    // remembered knee (bestConns) with exponential backoff when a probe fails, and halve back
    // toward base after TRIM_WINDOWS calm windows (independent of the backoff). Mutates pool
    // controller state + mNumberOfConnections (via setPoolNumConn), so non-const. Body in
    // src/transfer/ws/ws_pool.cpp.
    void runGoodputGateLocked(const UploadEngine::Impl& impl, unsigned char ceilingIn);

#ifndef NDEBUG
    unsigned countOpenConnectionsLocked() const
    {
        unsigned openConnections = 0;
        for (const auto* conn: mConns)
        {
            if (conn && conn->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN)
            {
                ++openConnections;
            }
        }
        return openConnections;
    }

    unsigned countConnectionsWithInFlightLocked() const
    {
        unsigned withInFlight = 0;
        for (const auto* conn: mConns)
        {
            if (conn && !conn->mChunksInFlight.empty())
            {
                ++withInFlight;
            }
        }
        return withInFlight;
    }

    void updateMaxConnectionsWithInFlightSeenLocked()
    {
        mMaxConnectionsWithInFlightSeen =
            std::max(mMaxConnectionsWithInFlightSeen, countConnectionsWithInFlightLocked());
    }
#endif

    bool stillActive()
    {
        if (mNumPoolFiles)
            return true; // grace via active files
        if (!mNumberOfConnections)
        {
            checkThreads();
            return !mActiveThreads.empty() || !mExitingThreads.empty();
        }
        setPoolNumConn(0);
        return true;
    }

    bool sameHostMaxSize(const std::pair<std::string, m_off_t>& urlMaxSize) const
    {
        constexpr std::size_t wsHostPrefixLength = sizeof("wss://") - 1;

        if (mMaxFileSize != urlMaxSize.second)
            return false;

        for (std::size_t i = wsHostPrefixLength; i < urlMaxSize.first.size() && i < mUrl.size(); ++i)
        {
            if (mUrl[i] != urlMaxSize.first[i])
                return false;
            if (mUrl[i] == '/')
                return true;
        }
        return false;
    }

    void pauseSending(const dstime ds)
    {
        const dstime nowDs = SteadyTime::ds();
        mPausedByServerUntil = nowDs + ds;
        // Touch mLastActive so a legitimate server-throttle window does not age into
        // SERVERTIMEOUT and trigger a redundant refreshPools().
        mLastActive = nowDs;
#ifndef NDEBUG
        // Throttle event histogram + min/max/stdev accumulators. dstime is signed
        // (int64_t); the explicit cast suppresses -Wsign-conversion for the unsigned
        // accumulators. `ds` is a duration here, never negative.
        const std::uint64_t dsU = static_cast<std::uint64_t>(ds);
        ++mThrottleEventCount;
        mThrottleEventTotalDs += dsU;
        mThrottleEventSumSqDs += dsU * dsU;
        if (mThrottleEventMinDs == 0 || dsU < mThrottleEventMinDs) mThrottleEventMinDs = dsU;
        if (dsU > mThrottleEventMaxDs) mThrottleEventMaxDs = dsU;
        // Throttle bucket boundaries in deciseconds (ds = 1/10 s). Field names encode
        // the human-readable second range (0-1s, 1-5s, 5-30s, 30s+).
        constexpr int kThrottleBucket0to1sMaxDs = 10;    // ≤ 1.0 s
        constexpr int kThrottleBucket1to5sMaxDs = 50;    // ≤ 5.0 s
        constexpr int kThrottleBucket5to30sMaxDs = 300;  // ≤ 30.0 s
        if (ds <= kThrottleBucket0to1sMaxDs) ++mThrottleBucket0to1s;
        else if (ds <= kThrottleBucket1to5sMaxDs) ++mThrottleBucket1to5s;
        else if (ds <= kThrottleBucket5to30sMaxDs) ++mThrottleBucket5to30s;
        else ++mThrottleBucket30sPlus;
#endif
    }

    bool throttledByServer()
    {
        if (!mPausedByServerUntil)
            return false;
        if (SteadyTime::difference(SteadyTime::ds(), mPausedByServerUntil) > 0)
        {
            mPausedByServerUntil = 0;
            return false;
        }
        return true;
    }

    // The value of throttledByServer() without clearing an expired stamp.
    bool throttledByServerPeek() const
    {
        return mPausedByServerUntil &&
               SteadyTime::difference(SteadyTime::ds(), mPausedByServerUntil) <= 0;
    }

    bool getWsUploadFile(dstime now, class UploadEngine::Impl& impl);
    WsUploadFile* findPreflightReadyCandidate(class UploadEngine::Impl& impl);
    WsUploadFile* findFile(std::uint32_t fileno, class UploadEngine::Impl& impl);
    // SDK-6775: work that should be drawing server responses: an uploading file that is not
    // paused or held, chunks in flight, or a queued resend whose owner is not paused or held (a
    // paused owner's resends stay parked, see nextChunk). The SERVERTIMEOUT refresh trigger reads
    // it. Caller holds uploadMutex.
    bool hasActiveSendWorkLocked(class UploadEngine::Impl& impl);
    bool nextChunk(WsChunk& chunk, class UploadEngine::Impl& impl, dstime* retryAfterDs = nullptr);
    void retryChunkLocked(const WsChunk& chunk);
    void retryChunk(const WsChunk& chunk);
    WsUploadFile* handshakeFailureCandidateLocked(dstime now) const;

    // Capped-exponential reconnect backoff with jitter (fix #3). Reads only the
    // worker-local consecutive-failure counter (no shared pool state), so it is
    // lock-free; named *Locked only for call-site convention (it is invoked from
    // the worker loop where lk may or may not be held). Returns a sleep duration in
    // deciseconds in [CONNRETRYINTERVAL, ~1.5*CONNRETRYMAXINTERVAL]. Defined out-of-
    // line in ws_pool.cpp.
    dstime reconnectBackoffDsLocked(int retryCount) const;

    void retryChunksOnTheWire(WsConn* ws);
    void retryChunksOnTheWireLocked(WsConn* ws);

    // Remove any queued/in-flight chunks for the specified file.
    // Must be called with UploadEngine::Impl::uploadMutex held.
    void purgeFileLocked(const std::uint32_t fileno);

    // Tier 2 D-cancel-only (loss-recovery): drop any QUEUED resend (mToResend) whose
    // (fileno,pos,len) matches exactly, so a chunk the server has already deduped
    // (opcode-2 AlreadyOnServer) is not re-read + re-sent on the next drain (the loss
    // amplifier). Touches ONLY mToResend -- never mChunksInFlight (the ack firewall) and
    // never mBytesConfirmed (no byte credit; the len-blind ack-match makes crediting on
    // opcode-2 unsafe). Caller must hold UploadEngine::Impl::uploadMutex.
    void purgeQueuedResendForRangeLocked(const std::uint32_t fileno,
                                         const m_off_t pos,
                                         const int len);

    void applyInFlightLocked(const std::uint32_t fileno);
    void applyInFlight(const std::uint32_t fileno);
    bool sendChunk(WsConn* ws, class UploadEngine::Impl& impl, dstime* retryAfterDs = nullptr);

    // Atomically `exchange(0)` each Release-safe throttle counter and
    // accumulate the previous values into `out`. Caller iterates over all pools.
    void addAndResetBenchThrottleStatsTo(UploadEngine::BenchThrottleSnapshot& out);

#ifndef NDEBUG
    void assignUploadingFileLocked(WsUploadFile* file) noexcept;
    void recordFirstByteSentLocked(WsUploadFile& file) noexcept;
    void recordUploadCompletedLocked(std::uint32_t fileno) noexcept;
    void recordWsUploadStatsSampleLocked(const class UploadEngine::Impl& impl);
    void addWsUploadStatsForTesting(UploadEngine::WsUploadStatsForTesting& out) const;
#endif
};

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD

#endif // MEGA_TRANSFER_WS_WSUPLOAD_INTERNAL_H
