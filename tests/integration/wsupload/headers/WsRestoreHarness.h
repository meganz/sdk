/**
 * @file WsRestoreHarness.h
 * @brief SDK-6775 shared harness for the restore / pinned-pool cells (SdkWsUploadRestoreTest and
 *        the pinned-stall families).
 *
 *  - E1 reader: UploadEngine::getRestoreSnapshotForTesting() and the other engine seams, marshalled
 *    to the client thread (they read client-thread state, and restartEngineForTesting() runs the
 *    engine's client-thread stop()/start()).
 *  - [WSG] census: a 1 Hz thread over E1 that prints one census line per sample and keeps maxima.
 *  - Restart oracle (RO, design §8.2): key fingerprints before/after a restart and from the
 *    completed node, non-zero key and IV, uniqueness per file, strict meta-MAC and a download via
 *    UploadIntegrityOracle, keygen lines, SAME_SLOT_RESTART note.
 *  - Verdict / INVALID helpers: an INVALID cell FAILS with the message prefix "INVALID_<code>:",
 *    never skips. Skips are only: hooks off, the SDK-6515 capability probe, the local-only guard.
 *  - URL -> urlh (first 8 lower-case hex digits of SHA-256), computed independently of the product.
 *  - A cell-scoped stdout echo of the SDK-6775 log lines (L1-L7), the handshake urlh line, the WS
 *    preflight keygen line and the requeue+refund lines, so a console without the SDK log (Windows
 *    Jenkins) carries them.
 *
 * Every accessor of the new engine seams exists in Debug builds only (#ifndef NDEBUG, the same
 * condition as MEGASDK_DEBUG_TEST_HOOKS_ENABLED); cells call WS_RESTORE_REQUIRE_HOOKS() first.
 */

#pragma once

#include "mega/logging.h"
#include "mega/testhooks.h"
#include "mega/wsupload.h"
#include "megaapi.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef MEGA_USE_WSUPLOAD

// Hooks off (NDEBUG): the seams are compiled out; the cells skip.
#ifdef NDEBUG
#define WS_RESTORE_REQUIRE_HOOKS() GTEST_SKIP() << "needs test hooks"
#else
#define WS_RESTORE_REQUIRE_HOOKS() \
    do \
    {} \
    while (0)
#endif

// Local-only cells (shaped or two-process) need R6775_LOCAL=1.
#define WS_RESTORE_REQUIRE_LOCAL() \
    if (!::mega::test::wsupload::restore::localOnlyAllowed()) \
    GTEST_SKIP() << "local-only: shaped/two-process"

// An INVALID verdict fails the cell (MR CI must see it); the message starts with
// "INVALID_<code>:".
#define WS_RESTORE_FAIL_INVALID(CODE, WHY) \
    FAIL() << ::mega::test::wsupload::restore::invalidMessage((CODE), (WHY))

namespace mega::test::wsupload::restore
{

// ---------------------------------------------------------------------------------------------
// Verdicts
// ---------------------------------------------------------------------------------------------

enum class InvalidCode
{
    NotEngaged,
    HealedEarly,
    SameHost,
    SamePool,
    NoAdmission,
    NotReproduced,
    Staging,
    Throttle,
    Shaping,
    Short,
    Fb,
};

const char* invalidCodeName(InvalidCode code);

// "INVALID_<CODE>: <why>"; also logged and echoed to stdout.
std::string invalidMessage(InvalidCode code, const std::string& why);

enum class VerdictClass
{
    Pass,
    RedAsRegistered,
    UnexpectedGreen,
    UnexpectedRed,
};

const char* verdictName(VerdictClass verdict);

// expectRed: the arm is registered RED for this cell; observedRed: the RED criterion held.
VerdictClass classifyVerdict(bool expectRed, bool observedRed);

// One "[R6775_VERDICT] cell=<cell> verdict=<name> <detail>" line to the SDK log and stdout.
void logVerdict(const std::string& cell, VerdictClass verdict, const std::string& detail);

// R6775_LOCAL=1 enables the local-only cells.
bool localOnlyAllowed();

// ---------------------------------------------------------------------------------------------
// Identities
// ---------------------------------------------------------------------------------------------

// First 8 lower-case hex digits of SHA-256(url), as the product logs it (urlh).
std::string urlHash8(const std::string& url);

// The key fingerprint of a completed node (AES key = k[0..3] ^ k[4..7], IV = k[4..5]); the same
// value E1 reports as keyFp for the file's key and IV. Empty if the node has no file key.
std::string keyFpFromNodeKey(const std::string* nodeKey);

// ---------------------------------------------------------------------------------------------
// Cell-scoped stdout echo (07 §10 "Jenkins logs")
// ---------------------------------------------------------------------------------------------

// Installs a tap as the SDK log output for its lifetime (the tap itself is a process-lifetime
// singleton, like MacGapLogWatch: a log output must outlive any thread still inside log()). The
// tap forwards every line and echoes those product lines to stdout as "[WSECHO <cell>] <line>"
// (a handshake line's [url=...] is redacted: the URL carries the upload token). It also records
// the keygen lines (L6 and the WS preflight "generated transferkey/ctriv" line) for the restart
// oracle. One echo at a time.
// The SDK has one log output: construct it AFTER the cell's UploadIntegrityOracle (or
// ScopedMacGapLogWatch) and pass forwardToMacGapWatch = true, so it forwards to that watch and
// hands the output back to it; otherwise it forwards to (and restores) the test logger.
class ScopedWsCellLogEcho
{
public:
    explicit ScopedWsCellLogEcho(std::string cell, bool forwardToMacGapWatch = false);
    ~ScopedWsCellLogEcho();
    ScopedWsCellLogEcho(const ScopedWsCellLogEcho&) = delete;
    ScopedWsCellLogEcho& operator=(const ScopedWsCellLogEcho&) = delete;

    struct KeygenLine
    {
        std::chrono::steady_clock::time_point when;
        std::string text;
    };

    // Keygen lines seen since `since` whose text contains `needle` (e.g. the local file name,
    // or "tag=<tag>" for L6).
    std::vector<KeygenLine> keygenLines(const std::string& needle,
                                        std::chrono::steady_clock::time_point since) const;
    // Every echoed line seen since `since` whose text contains `needle`.
    std::vector<KeygenLine> lines(const std::string& needle,
                                  std::chrono::steady_clock::time_point since) const;
    std::size_t echoedLines() const;
    // Also records (for lines(), without echoing them) the lines containing `needle`, for the
    // rest of this echo (one needle; empty: none).
    void alsoRecord(const std::string& needle);

private:
    bool mForwardToMacGapWatch;
};

} // namespace mega::test::wsupload::restore

#ifndef NDEBUG

#include "integrity/headers/UploadIntegrityOracle.h"

namespace mega::test::wsupload::restore
{

using Snapshot = ::mega::ws::UploadEngine::RestoreSnapshotForTesting;

// ---------------------------------------------------------------------------------------------
// E1 and the engine seams (client thread)
// ---------------------------------------------------------------------------------------------

// E1. False on a client-thread timeout; out.found == false when the client has no WS engine.
bool fetchRestoreSnapshot(::mega::MegaApi& api, Snapshot& out, int timeoutSeconds = 10);

// E1 with the client thread's clock right before and right after the engine built it: the engine
// read its own clock (the reference of every age in the snapshot) between the two.
struct TimedSnapshot
{
    Snapshot s;
    std::chrono::steady_clock::time_point before;
    std::chrono::steady_clock::time_point after;
};

bool fetchRestoreSnapshotTimed(::mega::MegaApi& api, TimedSnapshot& out, int timeoutSeconds = 10);
bool resetHighWaterMarks(::mega::MegaApi& api, int timeoutSeconds = 10);
// True if a refresh was launched.
bool forceRefreshPools(::mega::MegaApi& api, int timeoutSeconds = 10);
// Re-applies the engine's connection limit to every non-retiring pool (UploadEngine::
// setMaxConnections starts the missing workers). MegaApi::setMaxConnections cannot do this: the
// client returns early when the value is unchanged.
bool rearmEnginePools(::mega::MegaApi& api, int conns, int timeoutSeconds = 10);
// stop() then start() of the engine, on the client thread. True once it returned.
bool restartEngine(::mega::MegaApi& api, int timeoutSeconds = 30);

const Snapshot::Pool* findPoolByUrlh(const Snapshot& s, const std::string& urlh);
const Snapshot::File* findFileByTag(const Snapshot& s, int tag);
const Snapshot::File* findFileByFileno(const Snapshot& s, std::uint32_t fileno);

// Restores every SDK-6775 hook to its default (observers, value seams, URL seams).
void clearRestoreHooks();

// Records onTransferRestored for its lifetime (restored PUTs: tag -> record).
class ScopedTransferRestoredRecorder
{
public:
    struct Record
    {
        int tag = 0;
        m_time_t lastAccessBefore = 0;
        m_time_t lastAccessAfter = 0;
        bool wsKept = false;
        std::string keyFp;
        bool keyZero = false;
        bool ivZero = false;
    };

    ScopedTransferRestoredRecorder();
    ~ScopedTransferRestoredRecorder();
    ScopedTransferRestoredRecorder(const ScopedTransferRestoredRecorder&) = delete;
    ScopedTransferRestoredRecorder& operator=(const ScopedTransferRestoredRecorder&) = delete;

    std::optional<Record> find(int tag) const;
    std::vector<Record> all() const;

private:
    struct State;
    std::shared_ptr<State> mState;
};

// ---------------------------------------------------------------------------------------------
// [WSG] census (07 §5)
// ---------------------------------------------------------------------------------------------

struct CensusSample
{
    long long tMs = 0;
    unsigned sending = 0; // pools with an uploading file and >= 1 OPEN connection
    unsigned adv1s = 0; // files whose confirmed bytes advanced since the previous sample
    unsigned open = 0;
    unsigned openPinned = 0;
    unsigned openPinnedWaiting = 0;
    unsigned openClass = 0;
    unsigned pinnedPools = 0;
    unsigned pinnedSending = 0;
    unsigned admitted = 0;
    std::map<int, unsigned> admittedPerClass;
    unsigned waiting = 0;
    unsigned classWithWork = 0;
    unsigned retiringWithWork = 0;
    std::uint64_t refreshes = 0;
    long long handoffGapMs = -1; // last measured L1-admit -> first-credit gap, -1 = none
};

// Summarises one E1 snapshot (prev: the previous snapshot, for adv1s; may be null).
CensusSample summariseSnapshot(const Snapshot& s, const Snapshot* prev);
std::string formatCensus(const std::string& cell, const CensusSample& c);

class WsgCensus
{
public:
    WsgCensus(::mega::MegaApi& api,
              std::string cell,
              std::chrono::milliseconds period = std::chrono::milliseconds(1000));
    ~WsgCensus(); // stops
    WsgCensus(const WsgCensus&) = delete;
    WsgCensus& operator=(const WsgCensus&) = delete;

    void start();
    void stop();

    struct Summary
    {
        unsigned samples = 0;
        unsigned timeouts = 0;
        unsigned maxSending = 0;
        unsigned maxPinnedSending = 0;
        unsigned maxOpen = 0;
        unsigned maxOpenPinned = 0;
        unsigned maxOpenPinnedWaiting = 0;
        unsigned maxAdmittedPerClass = 0;
        std::vector<long long> handoffGapsMs;
        std::optional<Snapshot> last;
    };

    Summary summary() const;

private:
    void run();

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
// Restart oracle RO (design §8.2)
// ---------------------------------------------------------------------------------------------

struct RestartOracleVerdict
{
    bool ok = true;
    std::vector<std::string> failures;
    std::vector<std::string> notes; // e.g. SAME_SLOT_RESTART
    std::string toString() const;
};

class RestartOracle
{
public:
    // level: Download by default (RO 6: >= 1 level-2 download per cell). expectedGateEvents: the
    // upload-gate (800042) events the cell registers, counted on their error lines; the run fails
    // on any other number (and on any MAC-gap line), the strict meta-MAC check per file stays.
    explicit RestartOracle(std::string cell,
                           ::mega::test::integrity::IntegrityLevel level =
                               ::mega::test::integrity::IntegrityLevel::Download,
                           int expectedGateEvents = 0);

    // "Before": E1 at the last pick (key snapshotted), or the restore hook for a file never
    // picked. Keyed by the transfer tag.
    void recordBefore(const Snapshot::File& f);
    void recordBefore(const ScopedTransferRestoredRecorder::Record& r);
    // A file with neither (picked and finished between two E1 samples): its dispatch keygen lines
    // (`[Transfer] keygen path=dispatch tag=<tag> `) stand in. RO 1 then needs exactly one, i.e.
    // the key was made once, at the dispatch, and never again before the completion.
    void recordBeforeFromKeygen(int tag, std::size_t dispatchKeygenLines);

    bool hasBefore(int tag) const
    {
        return mBefore.count(tag) > 0;
    }

    // "After": E1 at the re-pick.
    void recordAfter(const Snapshot::File& f);
    // A relaunch numbers the transfers again: moves the sides recorded under each old tag to the
    // new tag of the same file (oldToNew, matched by file name by the caller), so RO 1 still
    // compares the pre-quit key with the node's.
    void rekeyTags(const std::map<int, int>& oldToNew);

    // RO 1-6 and 8 for the completed node of `tag`; RO 7 when `echo` is given (keygen lines for
    // `keygenNeedle` after `restartAt`). Each call verifies one file.
    RestartOracleVerdict check(::mega::MegaApi& api,
                               int tag,
                               ::mega::MegaNode* node,
                               const fs::path& localPath,
                               const ScopedWsCellLogEcho* echo = nullptr,
                               const std::string& keygenNeedle = {},
                               std::chrono::steady_clock::time_point restartAt = {});

    // Run-wide: no MAC-gap lines, no unexpected 800042/3, and >= 1 download when the level is
    // Download. Call once at the end of the cell.
    RestartOracleVerdict finish();

    ::mega::test::integrity::UploadIntegrityOracle& integrity()
    {
        return mIntegrity;
    }

private:
    struct Side
    {
        bool set = false;
        std::uint32_t fileno = 0;
        std::string urlh;
        std::string keyFp;
        bool keyZero = false;
        bool ivZero = false;
        // recordBeforeFromKeygen: no fingerprint; the number of dispatch keygen lines instead.
        bool fromKeygen = false;
        std::size_t keygenLines = 0;
    };

    std::string mCell;
    ::mega::test::integrity::UploadIntegrityOracle mIntegrity;
    std::map<int, Side> mBefore;
    std::map<int, Side> mAfter;
    std::set<std::string> mNodeFps;
    std::size_t mVerified = 0;
};

} // namespace mega::test::wsupload::restore

#endif // NDEBUG

#endif // MEGA_USE_WSUPLOAD
