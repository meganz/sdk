#pragma once

#include "types.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mega
{

class MegaClient;
struct Transfer;

// class File;

namespace ws
{

namespace detail
{

// Internal parser helper exposed so unit tests can cover inbound WS frame validation directly.
enum class InboundFrameValidationResult
{
    Ok,
    TooShort,
    BadCrc,
};

// Header used by inbound chunk frames: [fileno:4B][chunkpos:m_off_t][event:1B]
constexpr int kInboundChunkResponseBytes =
    static_cast<int>(sizeof(std::uint32_t) + sizeof(m_off_t) + sizeof(signed char));
constexpr int kInboundFrameTrailerCrcBytes = static_cast<int>(sizeof(std::uint32_t));
constexpr int kMinInboundFrameBytes = kInboundChunkResponseBytes + kInboundFrameTrailerCrcBytes;

InboundFrameValidationResult validateInboundFrame(const char* msg, int len);

} // namespace detail

/**
 * UploadEngine: WebSocket upload executor for PUT transfers.
 * Maintains a queue mirror, size-class pools, WS sends, and progress callbacks.
 */
class UploadEngine
{
public:
    enum class PreflightStartResult : std::uint8_t
    {
        Ready,        // preflight completed and result consumable now
        Pending,      // queued/running (or racing with completion)
        NotScheduled, // not startable now and not worth waiting for: rejected before
                      // queueing (e.g. back-pressure cap), or preflight ran and failed;
                      // the failure action will detach the transfer
    };

    enum class FailureDisposition : std::uint8_t
    {
        Retryable,
        Permanent
    };

    struct WsTransferStats
    {
        m_off_t meanSpeedBytesPerSecond = 0;
        // Per-transfer circular mean upload speed (SpeedController window, ACK-based).
        m_off_t windowSpeedBytesPerSecond = 0;
        std::chrono::milliseconds avgStartTransferTime{0};
        double failedRequestRatio = 0.0;
    };

    // Callbacks are invoked by the engine thread. MegaClient should bounce
    // them to its own thread if required.
    struct Callbacks
    {

        // Preflight before starting a new file.
        // Use this to run the upload "prep" that dispatchTransfers() performs for legacy PUTs
        // (e.g., FA scheduling, metadata checks).
        std::function<PreflightStartResult(Transfer&)> preflightStart;

        // File selected to start sending (first chunk about to be read)
        std::function<void(Transfer&)> onStart;

        // Cumulative bytes confirmed by the server (ACKed). Called frequently.
        std::function<void(Transfer&, m_off_t confirmed)> onProgress;

        // Terminal failure for this attempt.
        // apierr is typically a negative Mega API error code.
        // aux carries extra WS context (if any).
        // disposition indicates whether legacy parity requires suppressing retries.
        std::function<void(Transfer&, int apierr, m_off_t aux, FailureDisposition disposition)>
            onFail;

        // Upload completed; small payload (server metadata) is provided.
        std::function<void(Transfer&, const char* payload, int len)> onComplete;

        // Back‑pressure gate: if provided and returns false, the engine will
        // not start a new file yet (but will keep pumping existing ones).
        std::function<bool()> canStartAnotherFile;
    };

    explicit UploadEngine(MegaClient&);
    ~UploadEngine();

    UploadEngine(const UploadEngine&) = delete;
    UploadEngine& operator=(const UploadEngine&) = delete;

    std::uint64_t instanceId() const noexcept;

    // Internal: clear the "refresh in flight" latch on this engine iff `id` still
    // matches `instanceId()`. Used by the refresh-pools callback orchestration in
    // wsupload.cpp so `WsPoolMgr` does not need friend access to `pImpl`.
    // Acquires `uploadMutex` internally; safe to call from the client thread.
    // Returns true if the latch was cleared (id matched), false otherwise.
    bool clearRefreshLatchForInstance(std::uint64_t id);

    // Internal: apply the outcome of a USC refresh attempt on this engine iff `id`
    // still matches `instanceId()`. On success, resets refresh-fail counters and
    // applies the refreshed URL set; on error, bumps the fail counter and programs
    // exponential backoff. In both cases, clears the "refresh in flight" latch at
    // the end. Acquires `uploadMutex` internally.
    // Returns true if the outcome was applied (id matched), false otherwise.
    bool applyRefreshResultForInstance(std::uint64_t id,
                                       Error e,
                                       std::vector<std::pair<std::string, m_off_t>>&& urls);

    // Bring engine online (spawns manager thread).
    void start();
    // Shutdown engine: stop scheduling new WS work and request worker threads to exit.
    void stop();
    bool isStopping() const;
    // S12 Cluster-E fix: true when no engine thread body is live — the bounded
    // locallogout quiesce probe (see MegaClient::wsLocallogoutCleanup).
    // S13 round-3: covers the manager thread too, not just pool workers, so a true
    // result guarantees the destructor joins return promptly (Cluster I+J).
    bool workersQuiesced() const;

    // S15 FIX-T regression seam: worker-loop iterations executed while stopping()
    // was true (<=1 per worker lifetime unless the loop-exit condition regresses).
    std::uint64_t workerItersWhileStopping() const;
    // Diagnostics for the quiesce-timeout leak log (Cluster I+J, S13).
    int liveWorkerCount() const;
    bool managerThreadLive() const;

    // Keep fresh filenos above `highestPersisted`, the highest ws_fileno of the persisted PUT
    // transfers, so that restored uploads keep their fileno and resume state (SDK-6600). Only
    // ever raises the counter (a lower value is a no-op) and never wraps it. Client thread.
    void reserveFileNos(std::uint32_t highestPersisted);

    // Mirror TransferList semantics (PUT only):
    void enqueue(Transfer& t); // addtransfer()
    // restartScan: the next pick in each size class is the first eligible file in the new queue
    // order (SDK-6860). The failure requeue passes false to keep the scan position, so the files
    // queued behind a failed upload start before its retry.
    void reposition(Transfer& t, Transfer* before /* nullptr=end */, bool restartScan = true);
    void pause(Transfer& t);
    void unpause(Transfer& t);
    // Predictive quota hold (SDK-6298): O(1) transition-only bit, toggled ONLY on
    // hold-state changes (never per-chunk/per-preflight). Same cost profile as
    // pause/unpause (one withFile under uploadMutex).
    void setQuotaHold(Transfer& t, bool held);
    void remove(Transfer& t);
    void setRetryUntil(Transfer& t, dstime when);
    void markFailed(Transfer& t, dstime retryUntil);

    // status
    bool isUploading(Transfer& t) const;

    // True while the engine holds this transfer's file (with its fileno and server slot).
    bool isTracked(const Transfer& t) const;

    // Drain any server-confirmed chunk MAC updates accumulated on the WS worker threads.
    //
    // The legacy HTTP PUT path updates Transfer::chunkmacs and persists them via
    // MegaClient::transfercacheadd() as chunks are confirmed. WS uploads must do
    // the same work, but without mutating Transfer from worker threads.
    //
    // Returns false if the transfer is not currently tracked by the engine.
    bool drainConfirmedChunkMacs(Transfer& t, std::vector<chunkmac_map>& out);

    // Get the WSS session URL currently used by this transfer (if any).
    //
    // Returns false if the transfer is not tracked or has not been assigned to a pool yet.
    bool getSessionUrl(Transfer& t, std::string& outUrl) const;

    // integration
    void setCallbacks(Callbacks cb);
    bool getTransferStats(const Transfer& t, WsTransferStats& stats) const;

    // Hint the engine that conditions may have changed (e.g. FA queue).
    void kick();

    // Wake worker threads waiting for preflight completion or new work.
    void notifyWorkers();

    // Hint WS worker threads to drop current socket sessions and reconnect later.
    // Useful to keep disconnect semantics aligned with legacy HTTP transfers.
    void notifyNetworkDisconnect();

    // Set desired WS per-transfer upload concurrency (worker threads per non-pinned pool).
    void setMaxConnections(unsigned char maxConnections);

    // Test-only types + accessors below are always-compile (not NDEBUG-gated)
    // so tests/integration/wsupload/headers/WsUploadDebugHelpers.h can include
    // this header in hooks-OFF builds where WSUPLOAD_REQUIRE_TEST_HOOKS()
    // expands to GTEST_SKIP at runtime but the body must still compile.
    // Release-build code-segment cost: ~80 LOC of dead types and forwarder
    // bodies, never reached at runtime.
    struct PoolStateForTesting
    {
        bool found = false;
        bool pinned = false;
        bool retiring = false;
        int numPoolFiles = 0;
        bool hasUploadingFile = false;
        bool hasReference = false;
        int numChunksInFlight = 0;
        unsigned queuedResends = 0;
        unsigned activeThreads = 0;
        unsigned exitingThreads = 0;
        unsigned openConnections = 0;
        unsigned connectionsWithInFlight = 0;
        unsigned maxConnectionsWithInFlightSeen = 0;
        // Exposed for B8 regression test: mPausedByServerUntil (deciseconds). Zero when
        // the pool is not currently throttled by the server.
        dstime pausedByServerUntilDs = 0;
        // C-7 escalation-gate observability (SDK-5360 fu8 S12). The gate's retryCount /
        // firstConnectFailureDs are pool-worker STACK locals; these mirrors are
        // last-writer-wins across workers, exact only at setMaxConnections(1) — the C-7
        // cell pins 1 connection for that reason.
        int gateRetryCount = 0;
        std::uint64_t gateNullCandidateStreak = 0;
        std::uint64_t gateEvaluationCount = 0;
    };

    struct WsUploadStatsForTesting
    {
        bool found = false;
        unsigned poolCount = 0;
        // Cumulative WsPoolMgr::refreshPools() invocations this run (engine-lifetime counter,
        // survives pool retirement). W1/N4 (SDK-5360 fu8): RSS peak tracks refresh-churn
        // VOLUME, not conn count (0/54/94/119 refreshes -> 105/170/169/208 MiB). Surfaced so
        // the bench can attribute peak RSS to churn per run and gate HR54 on churn-free reps.
        std::uint64_t refreshPoolsCount = 0;
        std::uint64_t uploadingFileOccupiedMs = 0;
        std::uint64_t lastAckToNextFirstByteSamples = 0;
        std::uint64_t lastAckToNextFirstByteTotalMs = 0;
        std::uint64_t lastAckToNextFirstByteMaxMs = 0;
        std::uint64_t allChunksInFlightBlockedMs = 0;
        std::uint64_t eligibleFileSampleCount = 0;
        std::uint64_t blockedByInFlightSampleCount = 0;
        std::uint64_t idleEligibleConnectionMs = 0;
        std::uint64_t idleEligibleConnectionSampleCount = 0;

        // Send-side counters (aggregated across pools/conns).
        std::uint64_t curlAgainSendCount = 0;
        std::uint64_t curlAgainRecvCount = 0;
        // E-3: Σ bytes curl_ws_send accepted across all conns. A deterministic
        // mid-chunk force-close test compares this to the file size to measure
        // whole-chunk re-send waste (accepted > fileSize today; ~= fileSize once
        // byte-resume lands).
        std::uint64_t totalCurlWsSendAcceptedBytes = 0;
        // # closeWS() teardowns that ran with a live partial frame (fix #6).
        std::uint64_t partialFrameTornDownCount = 0;
        // Peak concurrent in-flight connections (max across pools) -- the
        // ACTUALLY-USED flow count. Surfaced for the flow-count experiment + bench
        // hygiene: the configured MEGA_BENCH_UPLOAD_CONNECTIONS may exceed the used
        // count (develop caps connections for small files), so the analysis verifies
        // configured == used per row.
        unsigned maxConnectionsWithInFlightSeen = 0;
        std::uint64_t haveSpaceFalseIters = 0;
        std::uint64_t haveSpaceFalseWaitMs = 0;
        std::uint64_t readyForDataFalseIters = 0;
        std::uint64_t readyForDataFalseWaitMs = 0;
        std::uint64_t throttleSleepIters = 0;
        std::uint64_t throttleSleepMs = 0;
        std::uint64_t backlogEmptyIters = 0;
        std::uint64_t backlogEmptyMs = 0;
        std::uint64_t bufferedAmountHighWater = 0;
        std::uint64_t chunksInFlightHighWater = 0;
        std::uint64_t chunkPrepTotalMs = 0;
        std::uint64_t chunkPrepMaxMs = 0;
        std::uint64_t chunkPrepN = 0;

        // Server throttle telemetry.
        std::uint64_t throttleEventCount = 0;
        std::uint64_t throttleEventTotalDs = 0;
        std::uint64_t throttleEventSumSqDs = 0;
        std::uint64_t throttleEventMinDs = 0;
        std::uint64_t throttleEventMaxDs = 0;
        std::uint64_t throttleBucket0to1s = 0;
        std::uint64_t throttleBucket1to5s = 0;
        std::uint64_t throttleBucket5to30s = 0;
        std::uint64_t throttleBucket30sPlus = 0;
        std::uint64_t throttleEventCodeCounts[16] = {};
        std::uint64_t simultaneousThrottledConnsMax = 0;
        std::uint64_t simultaneousThrottledConnsSamples = 0;
        std::uint64_t simultaneousThrottledConnsSum = 0;
        std::uint64_t throttleRecoveryAckSamples = 0;
        std::uint64_t throttleRecoveryAckTotalMs = 0;
        std::uint64_t throttleRecoveryAckMaxMs = 0;

        // SDK-5360 folder-upload fan-out. Client-lifetime high-water marks mirrored from
        // MegaClient (NOT per-pool, so they are copied in wholesale rather than folded):
        // how many speculative preflight requests were outstanding at once, and how deep
        // the ws->client action FIFO (shared by preflight, onStart and onProgress) grew.
        std::uint64_t preflightRequestsPeak = 0;
        std::uint64_t clientActionQueuePeak = 0;
    };

    bool getPoolStateForTesting(const std::string& url, PoolStateForTesting& out) const;
    bool getWsUploadStatsForTesting(WsUploadStatsForTesting& out) const;
    bool isTrackedForTesting(const Transfer& t) const;
    std::uintptr_t getFilePoolIdForTesting(Transfer& t) const;
    // Unit-test seams on the engine's own WsUploadFile for t; both take uploadMutex. The first
    // applies a confirmed chunk's MAC update the way an ack does (false if t is not tracked), the
    // second returns the file's send head (-1 if t is not tracked).
    bool applyConfirmedChunkMacForTesting(Transfer& t, m_off_t pos, const chunkmac_map& macs);
    m_off_t headPosForTesting(Transfer& t) const;
    // SDK-6860 unit-test seam: the transfer nextEligible() picks for a pool of sizes [min, max)
    // that is not bound to any file (no preflight, no pool binding); takes uploadMutex.
    Transfer* nextEligibleForTesting(m_off_t min, m_off_t max);

    // Release-safe per-iter throttle snapshot consumed by the bench framework
    // (`tests/integration/bench_framework/`). Atomically swaps the underlying
    // `WsPool::mBenchThrottle*` accumulators to zero across all pools and
    // returns the previous values, so each iter's snapshot is independent.
    // Always-compile (NOT gated on MEGASDK_DEBUG_TEST_HOOKS_ENABLED) because
    // `MEGA_BENCH_FRAMEWORK_ENABLED` is independent of test-hooks.
    struct BenchThrottleSnapshot
    {
        std::int64_t event6Count = 0;
        std::int64_t event6TotalMs = 0;
        std::int64_t pauseCount = 0;
        std::int64_t pauseTotalMs = 0;
    };
    BenchThrottleSnapshot getAndResetBenchThrottleStats();

#ifndef NDEBUG // == MEGASDK_DEBUG_TEST_HOOKS_ENABLED (testhooks.h)
    // SDK-6775 test seams (Debug builds only; tests guard their use with #ifndef NDEBUG).
    // Engine-side high-water marks, folded by WsPoolMgr::checkPools under uploadMutex and reset
    // by resetHighWaterMarksForTesting(). "Sending" = a pool with an uploading file and at least
    // one OPEN connection; a head = such a pool, counted in the size class of its file.
    struct RestoreHwmForTesting
    {
        unsigned hwmPools = 0;
        unsigned hwmClassPools = 0;
        unsigned hwmPinnedPools = 0;
        unsigned hwmPinnedUrlsWithWork = 0; // distinct URLs of sending pinned pools
        unsigned hwmPinnedSending = 0;
        unsigned hwmOpenConnsClass = 0;
        unsigned hwmOpenConnsPinned = 0;
        unsigned hwmOpenConnsTotal = 0;
        unsigned hwmPoolsWithOpenConns = 0;
        unsigned hwmFilesWithBytesInFlight = 0;
        unsigned hwmRetiringPoolsWithWork = 0;
        unsigned hwmHeadsPerClass = 0;
        unsigned hwmAdmittedPerClass = 0; // admitted restored-upload URLs in one size class
        std::uint64_t passes = 0; // checkPools passes folded since the last reset
    };

    // E1: one consistent snapshot of the engine (taken under uploadMutex; call it on the client
    // thread). Ages are in ds, -1 = not available. Fields of mechanisms that do not exist yet keep
    // their defaults (admissionVariant 0: no admission).
    struct RestoreSnapshotForTesting
    {
        struct Conn
        {
            std::uint16_t localPort = 0;
            int readyState = 0; // WsConn::ReadyState: 0 CONNECTING, 1 OPEN, 2 CLOSING, 3 CLOSED
            bool forceReconnect = false;
            unsigned inFlightChunks = 0;
            std::uint64_t inFlightBytes = 0;
            dstime lastInboundAgeDs = -1;
            dstime lastSendAgeDs = -1;
            dstime sendEnteredAgeDs = -1;
            dstime openedAgeDs = -1;
        };

        struct Pool
        {
            std::string url;
            std::string urlh;
            bool pinned = false;
            bool retiring = false;
            bool admitted = false;
            bool waiting = false;
            int cls = -1; // size class (class pools: their index in bounds)
            unsigned targetConns = 0;
            unsigned activeThreads = 0;
            unsigned openConns = 0;
            bool hasUploadingFile = false;
            int numPoolFiles = 0;
            std::uint64_t boutBytes = 0; // bytes in flight over the OPEN connections
            double rpBps = 0;
            std::string rateSrc;
            int episode = 0;
            dstime noReferenceSinceAgeDs = -1;
            bool hasLiveReference = false;
            std::vector<Conn> conns;
        };

        struct File
        {
            std::uint32_t fileno = 0;
            int tag = 0; // the Transfer's tag (read on the client thread)
            std::string urlh; // of the bound pool's URL, else of the session URL hint
            bool hinted = false; // restored with a session URL hint (pinned)
            m_off_t size = 0;
            int cls = -1;
            bool paused = false;
            bool quotaHeld = false;
            bool admissionHeld = false;
            bool bound = false;
            m_off_t confirmed = 0;
            bool keySnapshotted = false; // key and IV taken from the Transfer at the last pick
            std::string keyFp; // see keyFpForTesting
            bool keyZero = false;
            bool ivZero = false;
        };

        bool found = false;
        int admissionVariant = 0;
        std::vector<m_off_t> bounds; // max size of each size class, 0 = unbounded
        std::uint64_t refreshPoolsCount = 0;
        std::vector<Pool> pools;
        std::vector<File> files;
        RestoreHwmForTesting hwm;
    };

    RestoreSnapshotForTesting getRestoreSnapshotForTesting() const;
    void resetHighWaterMarksForTesting();
    // One refreshPools() that bypasses only the success-side throttle (WS_REFRESH_MIN_INTERVAL);
    // the failure backoff and the in-flight latch still apply. True if a refresh was launched.
    bool forceRefreshPoolsForTesting();
    // stop() then start() on this engine (client thread: start() marks the quota ledger dirty).
    void restartEngineForTesting();

    // Header-only (inline), so they link in every Debug build, with or without MEGA_USE_WSUPLOAD.
    // First 8 lower-case hex digits of SHA-256(url): the URL's log/test identity (no token).
    static std::string urlHashForTesting(const std::string& url)
    {
        return sha256Hex8ForTesting(url);
    }

    // First 8 lower-case hex digits of SHA-256(key || ctriv bytes): compares a file's key and IV
    // across a restart without exposing them. Equals the value derived from the completed node's
    // key (AES key = k[0..3] ^ k[4..7], IV = k[4..5]).
    static std::string keyFpForTesting(const byte* key, std::size_t keyLen, std::int64_t ctriv)
    {
        std::string material(reinterpret_cast<const char*>(key), keyLen);
        material.append(reinterpret_cast<const char*>(&ctriv), sizeof(ctriv));
        return sha256Hex8ForTesting(material);
    }

    static std::string sha256Hex8ForTesting(const std::string& data)
    {
        HashSHA256 hash;
        hash.add(reinterpret_cast<const byte*>(data.data()), static_cast<unsigned>(data.size()));
        std::string digest;
        hash.get(&digest);
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        for (std::size_t i = 0; i < 4 && i < digest.size(); ++i)
        {
            const auto c = static_cast<unsigned char>(digest[i]);
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
        return out;
    }
#endif

    // Set desired WS upload speed limit in bytes per second (<=0 means unlimited).
    void setMaxUploadSpeed(m_off_t bytesPerSecond);

    class Impl; // pImpl keeps heavy includes out of headers

private:
    std::unique_ptr<Impl> pImpl;
};

// Small helper to flip PUTs to ws mode
bool wsEnabled(const MegaClient&);

} // namespace ws
} // namespace mega
