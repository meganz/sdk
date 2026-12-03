/**
 * @file WsRestoreHarness.cpp
 * @brief SDK-6775 shared harness for the restore / pinned-pool cells. See WsRestoreHarness.h.
 */

#include "wsupload/headers/WsRestoreHarness.h"

#include "integrity/headers/MetaMacCheck.h"
#include "integrity/headers/UploadIntegrityOracle.h" // splitNodeKey (hooks-off too)
#include "mega/logging.h"
#include "megaapi_impl.h"
#include "test.h"
#include "wsupload/headers/WsOneShotHelper.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <future>
#include <iostream>
#include <sstream>

namespace mega::test::wsupload::restore
{

namespace
{

std::mutex& stdoutMutex()
{
    static std::mutex m;
    return m;
}

void printStdout(const std::string& line)
{
    std::lock_guard<std::mutex> g(stdoutMutex());
    std::cout << line << std::endl;
}

std::string sha256Hex8(const std::string& data)
{
    ::mega::HashSHA256 hash;
    hash.add(reinterpret_cast<const ::mega::byte*>(data.data()),
             static_cast<unsigned>(data.size()));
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

// The product lines the cell echo copies to stdout: every line family the stall log lint reads
// (a Windows / macOS CI console has no SDK log), plus the handshake BEGIN line with its urlh.
constexpr const char* kEchoPatterns[] = {
    "[WsAdmit] ", // L1, L7
    "[WsPoolMgr::checkPools] ack-stall: ", // L2
    "[WsStall] ", // L3 and the void line of a fire the connection outlived
    "[WsConn] send blocked", // L4
    "[WsConn] close conn=", // L5
    "[Transfer] keygen path=dispatch", // L6
    "generated transferkey/ctriv", // WS preflight keygen line
    "localfilename.empty() -> prepare", // WS fresh preflight (the keygen denominator)
    "requeue+refund", // requeue+refund lines
    "upload-completed frame", // L8 (the retirement clock)
    "[WsRefresh] ", // refresh reasons
    "event == 5 distress", // server distress on a connection (the stall cells' frame record)
    "pinned session URL failed to connect", // pinned handshake invalidation
    "refreshed pools (", // size classes of a USC reply
    "Transfer (UPLOAD) starting", // fresh uploads
    "Found mac gaps", // MAC integrity
    "missing chunk MACs", // 800042 / 800043
};
constexpr const char* kHandshakeLine = "[CurlHttpIO::wsHandshake] BEGIN";
constexpr const char* kHandshakeUrlh = "[urlh=";
constexpr const char* kKeygenPatterns[] = {"[Transfer] keygen path=dispatch",
                                           "generated transferkey/ctriv"};
// Bound on the recorded lines of one cell.
constexpr std::size_t kMaxRecordedLines = 50000;

bool contains(const std::string& s, const char* needle)
{
    return s.find(needle) != std::string::npos;
}

// "[url=<anything>]" -> "[url=<redacted>]".
std::string redactUrl(std::string line)
{
    const auto start = line.find("[url=");
    if (start == std::string::npos)
    {
        return line;
    }
    const auto end = line.find(']', start);
    line.replace(start + 5,
                 (end == std::string::npos ? line.size() : end) - (start + 5),
                 "<redacted>");
    return line;
}

// The SDK log output while a ScopedWsCellLogEcho is alive. Never destroyed (see the header).
class WsCellLogTap: public ::mega::Logger
{
public:
    static WsCellLogTap& instance()
    {
        static auto* tap = new WsCellLogTap();
        return *tap;
    }

    void start(const std::string& cell, ::mega::Logger& forwardTo)
    {
        {
            std::lock_guard<std::mutex> g(mMutex);
            mCell = cell;
            mKeygen.clear();
            mLines.clear();
            mEchoed = 0;
            mRecordOnly.clear();
            mHasRecordOnly.store(false, std::memory_order_relaxed);
        }
        mForwardTo.store(&forwardTo, std::memory_order_release);
        ::mega::SimpleLogger::setOutputClass(this);
    }

    void stop(::mega::Logger& restoreTo)
    {
        ::mega::SimpleLogger::setOutputClass(&restoreTo);
        // A thread already inside log() keeps forwarding to the previous target, which is
        // still alive (both targets are process-lifetime objects).
        mForwardTo.store(&restoreTo, std::memory_order_release);
    }

    void log(const char* time,
             int loglevel,
             const char* source,
             const char* message
#ifdef ENABLE_LOG_PERFORMANCE
             ,
             const char** directMessages,
             size_t* directMessagesSizes,
             unsigned numberMessages
#endif
             ) override
    {
        std::string entry = message ? message : "";
#ifdef ENABLE_LOG_PERFORMANCE
        for (unsigned i = 0; i < numberMessages; ++i)
        {
            entry.append(directMessages[i], directMessagesSizes[i]);
        }
#endif
        inspect(entry);
        mForwardTo.load(std::memory_order_acquire)
            ->log(time,
                  loglevel,
                  source,
                  message
#ifdef ENABLE_LOG_PERFORMANCE
                  ,
                  directMessages,
                  directMessagesSizes,
                  numberMessages
#endif
            );
    }

    std::vector<ScopedWsCellLogEcho::KeygenLine>
        keygenLines(const std::string& needle, std::chrono::steady_clock::time_point since) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        std::vector<ScopedWsCellLogEcho::KeygenLine> out;
        for (const auto& k: mKeygen)
        {
            if (k.when >= since && (needle.empty() || k.text.find(needle) != std::string::npos))
            {
                out.push_back(k);
            }
        }
        return out;
    }

    std::vector<ScopedWsCellLogEcho::KeygenLine>
        lines(const std::string& needle, std::chrono::steady_clock::time_point since) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        std::vector<ScopedWsCellLogEcho::KeygenLine> out;
        for (const auto& l: mLines)
        {
            if (l.when >= since && (needle.empty() || l.text.find(needle) != std::string::npos))
            {
                out.push_back(l);
            }
        }
        return out;
    }

    void setRecordOnly(const std::string& needle)
    {
        std::lock_guard<std::mutex> g(mMutex);
        mRecordOnly = needle;
        mHasRecordOnly.store(!needle.empty(), std::memory_order_relaxed);
    }

    std::size_t echoed() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mEchoed;
    }

private:
    WsCellLogTap():
        mForwardTo(&testOutputLogger())
    {}

    void inspect(const std::string& entry)
    {
        bool echo = contains(entry, kHandshakeLine) && contains(entry, kHandshakeUrlh);
        for (const char* p: kEchoPatterns)
        {
            echo = echo || contains(entry, p);
        }
        if (!echo)
        {
            if (mHasRecordOnly.load(std::memory_order_relaxed))
            {
                std::lock_guard<std::mutex> g(mMutex);
                if (!mRecordOnly.empty() && contains(entry, mRecordOnly.c_str()) &&
                    mLines.size() < kMaxRecordedLines)
                {
                    mLines.push_back({std::chrono::steady_clock::now(), entry});
                }
            }
            return;
        }
        bool keygen = false;
        for (const char* p: kKeygenPatterns)
        {
            keygen = keygen || contains(entry, p);
        }
        std::string cell;
        {
            std::lock_guard<std::mutex> g(mMutex);
            cell = mCell;
            ++mEchoed;
            if (keygen)
            {
                mKeygen.push_back({std::chrono::steady_clock::now(), entry});
            }
            if (mLines.size() < kMaxRecordedLines)
            {
                mLines.push_back({std::chrono::steady_clock::now(), entry});
            }
        }
        printStdout("[WSECHO " + cell + "] " + redactUrl(entry));
    }

    std::atomic<::mega::Logger*> mForwardTo;
    mutable std::mutex mMutex;
    std::string mCell;
    std::vector<ScopedWsCellLogEcho::KeygenLine> mKeygen;
    std::vector<ScopedWsCellLogEcho::KeygenLine> mLines; // every echoed line
    std::size_t mEchoed = 0;
    std::string mRecordOnly; // alsoRecord()
    std::atomic<bool> mHasRecordOnly{false};
};

::mega::Logger& echoForwardTarget(const bool forwardToMacGapWatch)
{
    if (forwardToMacGapWatch)
    {
        return ::mega::test::integrity::MacGapLogWatch::instance();
    }
    return testOutputLogger();
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Verdicts
// ---------------------------------------------------------------------------------------------

const char* invalidCodeName(const InvalidCode code)
{
    switch (code)
    {
        case InvalidCode::NotEngaged:
            return "NOT_ENGAGED";
        case InvalidCode::HealedEarly:
            return "HEALED_EARLY";
        case InvalidCode::SameHost:
            return "SAME_HOST";
        case InvalidCode::SamePool:
            return "SAME_POOL";
        case InvalidCode::NoAdmission:
            return "NO_ADMISSION";
        case InvalidCode::NotReproduced:
            return "NOT_REPRODUCED";
        case InvalidCode::Staging:
            return "STAGING";
        case InvalidCode::Throttle:
            return "THROTTLE";
        case InvalidCode::Shaping:
            return "SHAPING";
        case InvalidCode::Short:
            return "SHORT";
        case InvalidCode::Fb:
            return "FB";
    }
    return "UNKNOWN";
}

std::string invalidMessage(const InvalidCode code, const std::string& why)
{
    const std::string msg = std::string("INVALID_") + invalidCodeName(code) + ": " + why;
    LOG_err << "[R6775_VERDICT] " << msg;
    printStdout("[R6775_VERDICT] " + msg);
    return msg;
}

const char* verdictName(const VerdictClass verdict)
{
    switch (verdict)
    {
        case VerdictClass::Pass:
            return "PASS";
        case VerdictClass::RedAsRegistered:
            return "RED_AS_REGISTERED";
        case VerdictClass::UnexpectedGreen:
            return "UNEXPECTED_GREEN";
        case VerdictClass::UnexpectedRed:
            return "UNEXPECTED_RED";
    }
    return "UNKNOWN";
}

VerdictClass classifyVerdict(const bool expectRed, const bool observedRed)
{
    if (expectRed)
    {
        return observedRed ? VerdictClass::RedAsRegistered : VerdictClass::UnexpectedGreen;
    }
    return observedRed ? VerdictClass::UnexpectedRed : VerdictClass::Pass;
}

void logVerdict(const std::string& cell, const VerdictClass verdict, const std::string& detail)
{
    const std::string line = "[R6775_VERDICT] cell=" + cell + " verdict=" + verdictName(verdict) +
                             (detail.empty() ? "" : " " + detail);
    LOG_info << line;
    printStdout(line);
}

bool localOnlyAllowed()
{
    const char* v = std::getenv("R6775_LOCAL");
    return v && std::string(v) == "1";
}

// ---------------------------------------------------------------------------------------------
// Identities
// ---------------------------------------------------------------------------------------------

std::string urlHash8(const std::string& url)
{
    return sha256Hex8(url);
}

std::string keyFpFromNodeKey(const std::string* nodeKey)
{
    const auto parts = ::mega::test::integrity::splitNodeKey(nodeKey);
    if (!parts.valid)
    {
        return {};
    }
    return sha256Hex8(parts.aesKey + parts.ctrIv);
}

// ---------------------------------------------------------------------------------------------
// Cell echo
// ---------------------------------------------------------------------------------------------

ScopedWsCellLogEcho::ScopedWsCellLogEcho(std::string cell, const bool forwardToMacGapWatch):
    mForwardToMacGapWatch(forwardToMacGapWatch)
{
    WsCellLogTap::instance().start(cell, echoForwardTarget(mForwardToMacGapWatch));
}

ScopedWsCellLogEcho::~ScopedWsCellLogEcho()
{
    WsCellLogTap::instance().stop(echoForwardTarget(mForwardToMacGapWatch));
}

std::vector<ScopedWsCellLogEcho::KeygenLine>
    ScopedWsCellLogEcho::keygenLines(const std::string& needle,
                                     const std::chrono::steady_clock::time_point since) const
{
    return WsCellLogTap::instance().keygenLines(needle, since);
}

std::vector<ScopedWsCellLogEcho::KeygenLine>
    ScopedWsCellLogEcho::lines(const std::string& needle,
                               const std::chrono::steady_clock::time_point since) const
{
    return WsCellLogTap::instance().lines(needle, since);
}

std::size_t ScopedWsCellLogEcho::echoedLines() const
{
    return WsCellLogTap::instance().echoed();
}

void ScopedWsCellLogEcho::alsoRecord(const std::string& needle)
{
    WsCellLogTap::instance().setRecordOnly(needle);
}

} // namespace mega::test::wsupload::restore

#ifndef NDEBUG

namespace mega::test::wsupload::restore
{

// ---------------------------------------------------------------------------------------------
// E1 and the engine seams
// ---------------------------------------------------------------------------------------------

bool fetchRestoreSnapshotTimed(::mega::MegaApi& api, TimedSnapshot& out, const int timeoutSeconds)
{
    return runOnClientThreadWithResult<TimedSnapshot>(
        api,
        out,
        timeoutSeconds,
        [](::mega::MegaClient* client, std::shared_ptr<std::promise<TimedSnapshot>> promise)
        {
            TimedSnapshot r;
            r.before = std::chrono::steady_clock::now();
            if (client && client->wsEngine())
            {
                r.s = client->wsEngine()->getRestoreSnapshotForTesting();
            }
            r.after = std::chrono::steady_clock::now();
            promise->set_value(std::move(r));
        });
}

bool fetchRestoreSnapshot(::mega::MegaApi& api, Snapshot& out, const int timeoutSeconds)
{
    TimedSnapshot r;
    if (!fetchRestoreSnapshotTimed(api, r, timeoutSeconds))
    {
        return false;
    }
    out = std::move(r.s);
    return true;
}

namespace
{
// Runs `fn(engine)` on the client thread; false on timeout or when there is no engine.
template<class Fn>
bool onClientEngine(::mega::MegaApi& api, const int timeoutSeconds, Fn fn)
{
    bool ok = false;
    return runOnClientThreadWithResult<bool>(
               api,
               ok,
               timeoutSeconds,
               [fn](::mega::MegaClient* client, std::shared_ptr<std::promise<bool>> promise)
               {
                   bool result = false;
                   if (client && client->wsEngine())
                   {
                       result = fn(*client->wsEngine());
                   }
                   promise->set_value(result);
               }) &&
           ok;
}
} // namespace

bool resetHighWaterMarks(::mega::MegaApi& api, const int timeoutSeconds)
{
    return onClientEngine(api,
                          timeoutSeconds,
                          [](::mega::ws::UploadEngine& engine)
                          {
                              engine.resetHighWaterMarksForTesting();
                              return true;
                          });
}

bool forceRefreshPools(::mega::MegaApi& api, const int timeoutSeconds)
{
    return onClientEngine(api,
                          timeoutSeconds,
                          [](::mega::ws::UploadEngine& engine)
                          {
                              return engine.forceRefreshPoolsForTesting();
                          });
}

bool rearmEnginePools(::mega::MegaApi& api, const int conns, const int timeoutSeconds)
{
    return onClientEngine(api,
                          timeoutSeconds,
                          [conns](::mega::ws::UploadEngine& engine)
                          {
                              engine.setMaxConnections(static_cast<unsigned char>(conns));
                              return true;
                          });
}

bool restartEngine(::mega::MegaApi& api, const int timeoutSeconds)
{
    // The engine's stop()/start() are client-thread operations: run both there, then kick the
    // pools like restartWsUploadEngineForTesting (WsUploadDebugHelpers.h) does.
    return onClientEngine(api,
                          timeoutSeconds,
                          [](::mega::ws::UploadEngine& engine)
                          {
                              engine.restartEngineForTesting();
                              engine.kick();
                              return true;
                          });
}

const Snapshot::Pool* findPoolByUrlh(const Snapshot& s, const std::string& urlh)
{
    for (const auto& p: s.pools)
    {
        if (p.urlh == urlh && !p.retiring)
        {
            return &p;
        }
    }
    return nullptr;
}

const Snapshot::File* findFileByTag(const Snapshot& s, const int tag)
{
    for (const auto& f: s.files)
    {
        if (f.tag == tag)
        {
            return &f;
        }
    }
    return nullptr;
}

const Snapshot::File* findFileByFileno(const Snapshot& s, const std::uint32_t fileno)
{
    for (const auto& f: s.files)
    {
        if (f.fileno == fileno)
        {
            return &f;
        }
    }
    return nullptr;
}

void clearRestoreHooks()
{
    std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
    auto& h = ::mega::globalMegaTestHooks;
    h.onWsConnOpened = nullptr;
    h.onWsConnClosed = nullptr;
    h.onWsPinnedInvalidated = nullptr;
    h.onWsAdmissionReleased = nullptr;
    h.onWsUscSizeClasses = nullptr;
    h.onWsPoolFreshnessAgeDs = nullptr;
    h.onWsPinnedUrlAgeS = nullptr;
    h.onTransferRestored = nullptr;
    h.wsUrlSeamHook.reset();
}

// ---------------------------------------------------------------------------------------------
// onTransferRestored recorder
// ---------------------------------------------------------------------------------------------

struct ScopedTransferRestoredRecorder::State
{
    mutable std::mutex mutex;
    std::map<int, Record> records;
};

ScopedTransferRestoredRecorder::ScopedTransferRestoredRecorder():
    mState(std::make_shared<State>())
{
    std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
    // The state is captured by value: a copy of the hook may outlive this object on the client
    // thread.
    ::mega::globalMegaTestHooks.onTransferRestored = [state = mState](int tag,
                                                                      m_time_t before,
                                                                      m_time_t after,
                                                                      bool wsKept,
                                                                      const std::string& keyFp,
                                                                      bool keyZero,
                                                                      bool ivZero)
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        state->records[tag] = Record{tag, before, after, wsKept, keyFp, keyZero, ivZero};
    };
}

ScopedTransferRestoredRecorder::~ScopedTransferRestoredRecorder()
{
    std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
    ::mega::globalMegaTestHooks.onTransferRestored = nullptr;
}

std::optional<ScopedTransferRestoredRecorder::Record>
    ScopedTransferRestoredRecorder::find(const int tag) const
{
    std::lock_guard<std::mutex> g(mState->mutex);
    const auto it = mState->records.find(tag);
    if (it == mState->records.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::vector<ScopedTransferRestoredRecorder::Record> ScopedTransferRestoredRecorder::all() const
{
    std::lock_guard<std::mutex> g(mState->mutex);
    std::vector<Record> out;
    for (const auto& kv: mState->records)
    {
        out.push_back(kv.second);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// [WSG] census
// ---------------------------------------------------------------------------------------------

CensusSample summariseSnapshot(const Snapshot& s, const Snapshot* prev)
{
    CensusSample c;
    c.refreshes = s.refreshPoolsCount;
    for (const auto& p: s.pools)
    {
        bool inFlight = false;
        for (const auto& conn: p.conns)
        {
            inFlight = inFlight || conn.inFlightChunks > 0;
        }
        const bool hasWork = p.hasUploadingFile || p.numPoolFiles > 0 || inFlight;
        const bool sending = p.hasUploadingFile && p.openConns > 0;
        c.open += p.openConns;
        c.sending += sending ? 1 : 0;
        if (p.pinned)
        {
            ++c.pinnedPools;
            c.openPinned += p.openConns;
            c.pinnedSending += sending ? 1 : 0;
            if (p.waiting)
            {
                ++c.waiting;
                c.openPinnedWaiting += p.openConns;
            }
            if (p.admitted)
            {
                ++c.admitted;
                ++c.admittedPerClass[p.cls];
            }
        }
        else
        {
            c.openClass += p.openConns;
            c.classWithWork += (!p.retiring && hasWork) ? 1 : 0;
        }
        c.retiringWithWork += (p.retiring && hasWork) ? 1 : 0;
    }
    if (prev)
    {
        for (const auto& f: s.files)
        {
            const Snapshot::File* before = findFileByFileno(*prev, f.fileno);
            c.adv1s += (before && f.confirmed > before->confirmed) ? 1 : 0;
        }
    }
    return c;
}

std::string formatCensus(const std::string& cell, const CensusSample& c)
{
    std::ostringstream os;
    os << "[WSG] cell=" << cell << " tMs=" << c.tMs << " sending=" << c.sending
       << " adv1s=" << c.adv1s << " open=" << c.open << " openPinned=" << c.openPinned
       << " openPinnedWaiting=" << c.openPinnedWaiting << " openClass=" << c.openClass
       << " pinnedPools=" << c.pinnedPools << " pinnedSending=" << c.pinnedSending
       << " admitted=" << c.admitted << " admittedPerClass=";
    bool first = true;
    for (const auto& kv: c.admittedPerClass)
    {
        os << (first ? "" : ",") << "c" << kv.first << ":" << kv.second;
        first = false;
    }
    if (first)
    {
        os << "-";
    }
    os << " waiting=" << c.waiting << " classWithWork=" << c.classWithWork
       << " retiringWithWork=" << c.retiringWithWork << " refreshes=" << c.refreshes
       << " handoffGapMs=" << c.handoffGapMs;
    return os.str();
}

WsgCensus::WsgCensus(::mega::MegaApi& api,
                     std::string cell,
                     const std::chrono::milliseconds period):
    mApi(api),
    mCell(std::move(cell)),
    mPeriod(period)
{}

WsgCensus::~WsgCensus()
{
    stop();
}

void WsgCensus::start()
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

void WsgCensus::stop()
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

WsgCensus::Summary WsgCensus::summary() const
{
    std::lock_guard<std::mutex> g(mMutex);
    return mSummary;
}

void WsgCensus::run()
{
    const auto t0 = std::chrono::steady_clock::now();
    std::optional<Snapshot> prev;
    // handoffGapMs: an admitted URL's first sample -> the first credit of a file on it.
    std::map<std::string, long long> admittedAtMs;
    std::map<std::uint32_t, m_off_t> confirmedAtAdmission;
    std::set<std::uint32_t> gapMeasured;
    long long lastGapMs = -1;
    // The first sample is taken at start: a short cell may end before one period.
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
        Snapshot s;
        const bool ok = fetchRestoreSnapshot(mApi, s, 2) && s.found;
        const long long tMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
        if (!ok)
        {
            std::lock_guard<std::mutex> g(mMutex);
            ++mSummary.timeouts;
            continue;
        }
        for (const auto& p: s.pools)
        {
            if (p.pinned && p.admitted && !admittedAtMs.count(p.urlh))
            {
                admittedAtMs[p.urlh] = tMs;
            }
        }
        for (const auto& f: s.files)
        {
            const auto admitted = admittedAtMs.find(f.urlh);
            if (admitted == admittedAtMs.end() || gapMeasured.count(f.fileno))
            {
                continue;
            }
            const auto base = confirmedAtAdmission.find(f.fileno);
            if (base == confirmedAtAdmission.end())
            {
                confirmedAtAdmission[f.fileno] = f.confirmed;
            }
            else if (f.confirmed > base->second)
            {
                lastGapMs = tMs - admitted->second;
                gapMeasured.insert(f.fileno);
                std::lock_guard<std::mutex> g(mMutex);
                mSummary.handoffGapsMs.push_back(lastGapMs);
            }
        }
        CensusSample c = summariseSnapshot(s, prev ? &*prev : nullptr);
        c.tMs = tMs;
        c.handoffGapMs = lastGapMs;
        const std::string line = formatCensus(mCell, c);
        LOG_info << line;
        printStdout(line);
        {
            std::lock_guard<std::mutex> g(mMutex);
            ++mSummary.samples;
            mSummary.maxSending = std::max(mSummary.maxSending, c.sending);
            mSummary.maxPinnedSending = std::max(mSummary.maxPinnedSending, c.pinnedSending);
            mSummary.maxOpen = std::max(mSummary.maxOpen, c.open);
            mSummary.maxOpenPinned = std::max(mSummary.maxOpenPinned, c.openPinned);
            mSummary.maxOpenPinnedWaiting =
                std::max(mSummary.maxOpenPinnedWaiting, c.openPinnedWaiting);
            for (const auto& kv: c.admittedPerClass)
            {
                mSummary.maxAdmittedPerClass = std::max(mSummary.maxAdmittedPerClass, kv.second);
            }
            mSummary.last = s;
        }
        prev = std::move(s);
    }
}

// ---------------------------------------------------------------------------------------------
// Restart oracle
// ---------------------------------------------------------------------------------------------

std::string RestartOracleVerdict::toString() const
{
    std::string out = ok ? "ok" : "FAILED";
    for (const auto& f: failures)
    {
        out += "\n  failure: " + f;
    }
    for (const auto& n: notes)
    {
        out += "\n  note: " + n;
    }
    return out;
}

namespace
{
::mega::test::integrity::IntegrityConfig
    roIntegrityConfig(const ::mega::test::integrity::IntegrityLevel level,
                      const int expectedGateEvents)
{
    ::mega::test::integrity::IntegrityConfig cfg;
    cfg.level = level;
    cfg.downloadCap = 1;
    cfg.expectedGateEvents = expectedGateEvents;
    return cfg;
}
} // namespace

RestartOracle::RestartOracle(std::string cell,
                             const ::mega::test::integrity::IntegrityLevel level,
                             const int expectedGateEvents):
    mCell(std::move(cell)),
    mIntegrity(mCell, roIntegrityConfig(level, expectedGateEvents))
{}

void RestartOracle::recordBefore(const Snapshot::File& f)
{
    if (!f.keySnapshotted)
    {
        return;
    }
    mBefore[f.tag] = Side{true, f.fileno, f.urlh, f.keyFp, f.keyZero, f.ivZero};
}

void RestartOracle::recordBefore(const ScopedTransferRestoredRecorder::Record& r)
{
    // The restore hook stands in only for a file never picked: an E1 record (taken at a pick)
    // wins.
    if (!mBefore.count(r.tag))
    {
        mBefore[r.tag] = Side{true, 0, {}, r.keyFp, r.keyZero, r.ivZero};
    }
}

void RestartOracle::recordBeforeFromKeygen(const int tag, const std::size_t dispatchKeygenLines)
{
    if (!mBefore.count(tag))
    {
        Side s;
        s.set = true;
        s.fromKeygen = true;
        s.keygenLines = dispatchKeygenLines;
        mBefore[tag] = s;
    }
}

void RestartOracle::recordAfter(const Snapshot::File& f)
{
    if (!f.keySnapshotted)
    {
        return;
    }
    mAfter[f.tag] = Side{true, f.fileno, f.urlh, f.keyFp, f.keyZero, f.ivZero};
}

void RestartOracle::rekeyTags(const std::map<int, int>& oldToNew)
{
    const auto rekey = [&oldToNew](std::map<int, Side>& sides)
    {
        std::map<int, Side> out;
        for (const auto& [tag, side]: sides)
        {
            const auto it = oldToNew.find(tag);
            if (it != oldToNew.end())
            {
                out[it->second] = side; // a moved side wins over a stale one at its new tag
            }
            else
            {
                out.emplace(tag, side);
            }
        }
        sides = std::move(out);
    };
    rekey(mBefore);
    rekey(mAfter);
}

RestartOracleVerdict RestartOracle::check(::mega::MegaApi& api,
                                          const int tag,
                                          ::mega::MegaNode* node,
                                          const fs::path& localPath,
                                          const ScopedWsCellLogEcho* echo,
                                          const std::string& keygenNeedle,
                                          const std::chrono::steady_clock::time_point restartAt)
{
    RestartOracleVerdict v;
    const auto fail = [&v](const std::string& why)
    {
        v.ok = false;
        v.failures.push_back(why);
    };

    // RO 1-3: fingerprints unchanged and equal to the node's, non-zero key and IV, unique.
    const std::string nodeFp = keyFpFromNodeKey(node ? node->getNodeKey() : nullptr);
    if (nodeFp.empty())
    {
        fail("RO1 the node has no file key");
    }
    const auto before = mBefore.find(tag);
    const auto after = mAfter.find(tag);
    if (before == mBefore.end())
    {
        fail("RO1 no 'before' fingerprint for tag " + std::to_string(tag));
    }
    const std::pair<const char*, const Side*> sides[] = {
        {"before", before == mBefore.end() ? nullptr : &before->second},
        {"after", after == mAfter.end() ? nullptr : &after->second}};
    for (const auto& [name, side]: sides)
    {
        if (!side)
        {
            continue;
        }
        if (side->fromKeygen)
        {
            if (side->keygenLines != 1)
            {
                fail("RO1 tag " + std::to_string(tag) + ": no pick sample and " +
                     std::to_string(side->keygenLines) +
                     " dispatch keygen line(s), expected exactly 1");
            }
            continue;
        }
        if (side->keyFp != nodeFp)
        {
            fail(std::string("RO1 keyFp ") + name + "=" + side->keyFp + " != node " + nodeFp);
        }
        if (side->keyZero || side->ivZero)
        {
            fail(std::string("RO2 zero ") + (side->keyZero ? "key" : "IV") + " (" + name + ")");
        }
    }
    v.notes.push_back(
        "keyFp before=" +
        (before == mBefore.end()   ? std::string("-") :
         before->second.fromKeygen ? "keygen(" + std::to_string(before->second.keygenLines) + ")" :
                                     before->second.keyFp) +
        " after=" + (after == mAfter.end() ? std::string("-") : after->second.keyFp) +
        " node=" + nodeFp);
    if (!nodeFp.empty() && !mNodeFps.insert(nodeFp).second)
    {
        fail("RO3 keyFp " + nodeFp + " already used by another file of the run");
    }

    // RO 2, 4, 6: non-zero and unique key/IV on the node, strict meta-MAC, download.
    const auto integrity = mIntegrity.verify(api, node, localPath);
    ++mVerified;
    if (!integrity.ok)
    {
        fail("RO4 integrity: " + integrity.reason);
    }

    // RO 7: no new key between the restart and the completion.
    if (echo && !keygenNeedle.empty())
    {
        const auto lines = echo->keygenLines(keygenNeedle, restartAt);
        if (!lines.empty())
        {
            fail("RO7 " + std::to_string(lines.size()) +
                 " keygen line(s) after the restart: " + lines.front().text);
        }
    }

    // RO 8: the slot before and after.
    if (before != mBefore.end() && after != mAfter.end())
    {
        const auto& b = before->second;
        const auto& a = after->second;
        v.notes.push_back("slot before=(" + b.urlh + "," + std::to_string(b.fileno) + ") after=(" +
                          a.urlh + "," + std::to_string(a.fileno) + ")");
        if (b.fileno && b.fileno == a.fileno && b.urlh == a.urlh)
        {
            v.notes.push_back("SAME_SLOT_RESTART");
        }
    }

    LOG_info << "[R6775_RO] cell=" << mCell << " tag=" << tag << " nodeFp=" << nodeFp
             << " ok=" << v.ok << " failures=" << v.failures.size();
    return v;
}

RestartOracleVerdict RestartOracle::finish()
{
    RestartOracleVerdict v;
    mIntegrity.logSummary();
    if (!mIntegrity.runOk())
    {
        v.ok = false;
        v.failures.push_back("RO5 run: failed=" + std::to_string(mIntegrity.failed()) +
                             " macGapLines=" + std::to_string(mIntegrity.gapLines()) +
                             " gateEvents=" + std::to_string(mIntegrity.gateEvents()));
    }
    if (mIntegrity.config().level == ::mega::test::integrity::IntegrityLevel::Download &&
        mVerified == 0)
    {
        v.ok = false;
        v.failures.push_back("RO6 no file verified, so no level-2 download");
    }
    return v;
}

} // namespace mega::test::wsupload::restore

#endif // NDEBUG
