/**
 * @file SdkRrLegacy_test.cpp
 * @brief Restart-resume (RR) bench family (SDK-6775), HTTP-upload arm: the twin of the WS restore
 *        cell SdkWsUploadRestoreTest.G_Restore for a build without MEGA_USE_WSUPLOAD (the legacy
 *        baseline of the cells GRestore, G8, RFast and RSlow).
 *
 * Same scenario, timing and row as the WS cell (BENCHMARKS.md "Restart-resume (RR) family"),
 * driven by tests/integration/run_bench.sh --rr:
 *  - stage (process 1, R6775_PHASE=stage, unshaped): N files of S bytes start at C=1 under the
 *    staging cap and are filled one at a time (the others paused) to the registered quit point
 *    (the first chunk boundary at or above PRE, RestartResumeBench.h quitPointWindow), then all
 *    are resumed under a cap that completes no further chunk; the quit point goes to stage.txt
 *    and session.txt in R6775_DIR (INVALID_STAGING outside the window) and the app hard-quits (no
 *    logout). The HTTP upload has no pool URL to rotate (every upload has its own upload URL),
 *    and it dispatches only about 30 s of work at the measured speed, hence the one-at-a-time fill;
 *  - restore (process 2, R6775_PHASE=restore, the measured process): relaunch on that cache under
 *    the held sc catch-up, apply C and no cap, release, wait for every file within W seconds;
 *  - fresh twin (R6775_TWIN=fresh, one process): the same files uploaded fresh at C.
 * Each run writes one RR row with arm=legacy (R6775_ARM overrides it): the aggregator axes from the
 * release point, the comparable axes measured as on the WS arm (active files, files with
 * progress, connections in use = the upload TransferSlots' connections), and every WS axis as a
 * structural 0 (wsEngine=0). MO: each completed file passes the strict integrity oracle (node
 * meta-MAC = local file, key and IV non-zero and unique) and one is downloaded.
 *
 * It runs only in a Debug build (the hold needs the test hooks) without MEGA_USE_WSUPLOAD, with
 * R6775_LOCAL=1; it skips otherwise. Parameters: R6775_N, R6775_C, R6775_S_MIB, R6775_PRE_MIB,
 * R6775_W_S, R6775_DIR, R6775_ACCOUNT, R6775_RR_CELL, R6775_OUT_JSON.
 */

#include "benchmark/headers/RestartResumeBench.h"
#include "integrity/headers/UploadIntegrityOracle.h"
#include "mega/scoped_helpers.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using ::mega::test::rrbench::clientBarrier;
using ::mega::test::rrbench::Clock;
using ::mega::test::rrbench::ComparableAxesSampler;
using ::mega::test::rrbench::envInt;
using ::mega::test::rrbench::envStr;
using ::mega::test::rrbench::fetchUploadsByName;
using ::mega::test::rrbench::kendallTau;
using ::mega::test::rrbench::kQuitCapBps;
using ::mega::test::rrbench::msSince;
using ::mega::test::rrbench::printLine;
using ::mega::test::rrbench::ProcMem;
using ::mega::test::rrbench::readProcMem;
using ::mega::test::rrbench::resetPeakRss;
using ::mega::test::rrbench::RrRow;
using ::mega::test::rrbench::ScCatchupHold;
using ::mega::test::rrbench::setMaxConnections;
using ::mega::test::rrbench::SplitSession;
using ::mega::test::rrbench::TransferRecorder;
using ::mega::test::rrbench::UploadState;
using ::mega::test::rrbench::writeRow;

#ifdef MEGA_USE_WSUPLOAD
constexpr bool kHttpUploadBuild = false;
#else
constexpr bool kHttpUploadBuild = true;
#endif

#ifdef NDEBUG
constexpr bool kTestHooks = false;
#else
constexpr bool kTestHooks = true;
#endif

constexpr std::size_t kMiB = 1024 * 1024;
constexpr long long kStageCapBps = 100000; // the WS cells' staging cap
// Fill cap of the HTTP arm. The HTTP upload limiter hands curl up to
// (cap - mean speed of the last 5 s) * 5 s bytes at once, sent at line rate (CurlHttpIO's upload
// read callback, SpeedController::SPEED_MEAN_CIRCULAR_BUFFER_SIZE_SECONDS). After a slow request or
// a resume that burst can carry a file several chunks past its target before the poll pauses it. A
// cap with cap * 5 s < one 1 MiB chunk keeps every burst under one chunk, so a file stops inside
// [T, T + 1 chunk] (quitPointWindow).
constexpr long long kLegacyFillBps = 190000;
static_assert(kLegacyFillBps * 5 < 1024 * 1024, "a limiter burst must stay under one chunk");
constexpr long long kFillTimeoutMs = 1800000; // 25 files of ~5.5 MiB at kLegacyFillBps take ~13 min

std::string invalidStaging(const std::string& why)
{
    const std::string m = "INVALID_STAGING: " + why;
    printLine("[R6775_INVALID] " + m);
    return m;
}

struct LegacyFile
{
    std::string name;
    fs::path path;
    std::size_t size = 0;
    ::m_off_t progressAtQuit = -1;
    ::m_off_t kept = -1; // confirmed bytes of the restored transfer at the validity gate
    int tag = 0;
};

// The HTTP-upload counterpart of the WS cells' RestoreDriver: the same staging steps, quit point,
// stage state, relaunch under the held sc catch-up and release, without pool URLs.
class LegacyRestoreDriver
{
public:
    LegacyRestoreDriver(::SdkTest& t, std::string cell, const int n, const std::size_t size):
        mT(t),
        mCell(std::move(cell)),
        mStamp(std::to_string(Clock::now().time_since_epoch().count()))
    {
        for (int i = 0; i < n; ++i)
        {
            LegacyFile f;
            f.name = "r6775_" + mCell + "_" + mStamp + "_" + std::to_string(i) + ".bin";
            f.size = size;
            mFiles.push_back(std::move(f));
        }
    }

    ~LegacyRestoreDriver()
    {
        cleanup();
    }

    LegacyRestoreDriver(const LegacyRestoreDriver&) = delete;
    LegacyRestoreDriver& operator=(const LegacyRestoreDriver&) = delete;

    ::mega::MegaApi& api()
    {
        return *mT.megaApi[0];
    }

    std::vector<LegacyFile>& files()
    {
        return mFiles;
    }

    std::vector<std::string> names() const
    {
        std::vector<std::string> out;
        for (const auto& f: mFiles)
        {
            out.push_back(f.name);
        }
        return out;
    }

    TransferRecorder& finishes()
    {
        return *mFinish;
    }

    // Local files in `dir` and the remote folder.
    void prepare(const fs::path& dir)
    {
        for (auto& f: mFiles)
        {
            f.path = dir / f.name;
            sdk_test::createRandomFile(f.path, f.size);
            mLocalCreated = true;
        }
        std::unique_ptr<::mega::MegaNode> root{api().getRootNode()};
        ASSERT_TRUE(root) << "no root node";
        mFolderName = "r6775_" + mCell + "_" + mStamp;
        mFolder = mT.createFolder(0, mFolderName.c_str(), root.get());
        ASSERT_NE(mFolder, ::mega::INVALID_HANDLE) << "remote folder creation failed";
        mFinish = std::make_unique<TransferRecorder>();
        api().addTransferListener(mFinish.get());
    }

    void startAll()
    {
        std::unique_ptr<::mega::MegaNode> folderNode{api().getNodeByHandle(mFolder)};
        ASSERT_TRUE(folderNode);
        ::mega::MegaUploadOptions options;
        options.mtime = ::mega::MegaUploadOptions::INVALID_CUSTOM_MOD_TIME;
        for (const auto& f: mFiles)
        {
            api().startUpload(path_u8string(f.path), folderNode.get(), nullptr, &options, nullptr);
        }
    }

    // Session 1: every file started at C=1 under the staging cap, then paused. The HTTP upload
    // dispatches only about 30 s of work at the measured upload speed
    // (MegaClient::dispatchTransfers), so under a cap it would run one file at a time; fill() fills
    // the paused files one by one instead.
    void stage()
    {
        ASSERT_TRUE(setMaxConnections(api(), 1)) << "setMaxConnections(1) failed";
        api().setMaxUploadSpeed(kStageCapBps);
        ASSERT_NO_FATAL_FAILURE(startAll());
        const auto t0 = Clock::now();
        std::size_t listed = 0;
        while (msSince(t0) < 120000)
        {
            std::map<std::string, UploadState> ups;
            listed = 0;
            if (fetchUploadsByName(api(), ups))
            {
                for (auto& f: mFiles)
                {
                    if (const auto it = ups.find(f.name); it != ups.end())
                    {
                        f.tag = it->second.tag;
                        ++listed;
                    }
                }
            }
            if (listed == mFiles.size())
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (listed != mFiles.size())
        {
            FAIL() << invalidStaging("only " + std::to_string(listed) + "/" +
                                     std::to_string(mFiles.size()) + " uploads were queued");
        }
        for (const auto& f: mFiles)
        {
            ASSERT_TRUE(pauseByTag(f.tag, true)) << invalidStaging("could not pause " + f.name);
        }
        printLine("[R6775_STAGE] cell=" + mCell + " arm=legacy staged=" + std::to_string(listed) +
                  " tMs=" + std::to_string(msSince(t0)));
    }

    // Resumes each staged file alone at kLegacyFillBps (a limiter burst stays under one chunk)
    // until its confirmed bytes reach `pre`, pauses it again (the request in flight is dropped),
    // then resumes every file under kQuitCapBps: at the quit no file is paused and each one is at
    // its registered quit point, as in the WS cells.
    void fill(const ::m_off_t pre)
    {
        mPre = pre;
        api().setMaxUploadSpeed(kLegacyFillBps);
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            ASSERT_TRUE(pauseByTag(mFiles[i].tag, false)) << invalidStaging("resume failed");
            bool filled = false;
            while (!filled && msSince(t0) < kFillTimeoutMs)
            {
                std::map<std::string, UploadState> ups;
                if (fetchUploadsByName(api(), ups))
                {
                    const auto it = ups.find(mFiles[i].name);
                    if (it == ups.end())
                    {
                        api().setMaxUploadSpeed(kStageCapBps);
                        FAIL() << invalidStaging("file " + std::to_string(i) +
                                                 " left the transfer list during the fill");
                    }
                    filled = it->second.confirmed >= pre;
                }
                if (!filled)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            }
            ASSERT_TRUE(pauseByTag(mFiles[i].tag, true)) << invalidStaging("pause failed");
            if (!filled)
            {
                api().setMaxUploadSpeed(kStageCapBps);
                FAIL() << invalidStaging("fill timeout");
            }
        }
        api().setMaxUploadSpeed(kQuitCapBps);
        for (const auto& f: mFiles)
        {
            ASSERT_TRUE(pauseByTag(f.tag, false)) << invalidStaging("resume failed");
        }
        printLine("[R6775_STAGE] cell=" + mCell +
                  " arm=legacy filled tMs=" + std::to_string(msSince(t0)));
    }

    // Confirmed bytes of every file just before the quit.
    void recordQuitPoint()
    {
        std::map<std::string, UploadState> ups;
        ASSERT_TRUE(fetchUploadsByName(api(), ups)) << "client thread did not answer";
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto it = ups.find(mFiles[i].name);
            if (it == ups.end())
            {
                FAIL() << invalidStaging("file " + std::to_string(i) +
                                         " finished or left before the quit");
            }
            mFiles[i].progressAtQuit = it->second.confirmed;
        }
    }

    // stage.txt (the WS cells' format; the URL column is "-") and session.txt; the caller then
    // hard-quits.
    void writeStageState(const fs::path& dir)
    {
        std::unique_ptr<char[]> session(mT.dumpSession());
        ASSERT_TRUE(session);
        ASSERT_TRUE(clientBarrier(api()));
        std::this_thread::sleep_for(std::chrono::seconds(2));
        // The quit point as late as possible, then the window check (INVALID_STAGING outside).
        ASSERT_NO_FATAL_FAILURE(recordQuitPoint());
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto why =
                ::mega::test::rrbench::quitPointViolation(i,
                                                          mFiles[i].progressAtQuit,
                                                          mPre,
                                                          static_cast<::m_off_t>(mFiles[i].size));
            if (!why.empty())
            {
                FAIL() << invalidStaging(why);
            }
        }
        {
            std::ofstream s(dir / "session.txt", std::ios::trunc);
            s << session.get() << "\n";
        }
        std::error_code ec;
        fs::permissions(dir / "session.txt",
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace,
                        ec);
        std::ofstream o(dir / "stage.txt", std::ios::trunc);
        o << "quitEpoch "
          << std::chrono::duration_cast<std::chrono::seconds>(
                 std::chrono::system_clock::now().time_since_epoch())
                 .count()
          << "\n";
        o << "folder " << mFolderName << "\n";
        o << "n " << mFiles.size() << "\n";
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto& f = mFiles[i];
            o << "file " << i << " " << f.name << " " << f.progressAtQuit << " " << f.size
              << " -\n";
        }
        mKeepState = true;
    }

    void hardQuit()
    {
        printLine("[R6775_STAGE] cell=" + mCell + " arm=legacy QUIT");
        if (mFinish && mT.megaApi[0])
        {
            mT.megaApi[0]->removeTransferListener(mFinish.get());
        }
        mHold.reset();
        mT.megaApi[0].reset();
        mT.mApi[0].megaApi = nullptr;
    }

    bool readStageState(const fs::path& dir, std::string& session)
    {
        std::ifstream s(dir / "session.txt");
        if (!std::getline(s, session) || session.empty())
        {
            return false;
        }
        std::ifstream in(dir / "stage.txt");
        std::string line;
        mFiles.clear();
        while (std::getline(in, line))
        {
            std::istringstream ls(line);
            std::string key;
            ls >> key;
            if (key == "folder")
            {
                ls >> mFolderName;
            }
            else if (key == "file")
            {
                std::size_t i = 0;
                LegacyFile f;
                long long prog = -1;
                ls >> i >> f.name >> prog >> f.size;
                f.progressAtQuit = prog;
                f.path = dir / "files" / f.name;
                if (mFiles.size() <= i)
                {
                    mFiles.resize(i + 1);
                }
                mFiles[i] = f;
            }
        }
        return !mFiles.empty();
    }

    // Process 2: resumeSession + fetchnodes on the configured instance under the held sc
    // catch-up. The restore starts at release().
    void relaunch(const char* session)
    {
        mFinish = std::make_unique<TransferRecorder>();
        api().addTransferListener(mFinish.get());
        mHold = std::make_unique<ScCatchupHold>(api());
        mT.mApi[0].resetlastEvent();
        ASSERT_NO_FATAL_FAILURE(mT.resumeSession(session));
        ::RequestTracker fetchTracker(&api());
        api().fetchNodes(&fetchTracker);
        ASSERT_EQ(::mega::API_OK, fetchTracker.waitForResult(300))
            << invalidStaging("fetchnodes did not complete while the sc catch-up was held");
        std::unique_ptr<::mega::MegaNode> root{api().getRootNode()};
        std::unique_ptr<::mega::MegaNode> folder{
            root ? api().getChildNode(root.get(), mFolderName.c_str()) : nullptr};
        mFolder = folder ? folder->getHandle() : ::mega::INVALID_HANDLE;
        printLine("[R6775_STAGE] cell=" + mCell + " arm=legacy RELAUNCHED");
    }

    void apply(const int conns, const long long capBps)
    {
        ASSERT_TRUE(setMaxConnections(api(), conns)) << "setMaxConnections failed";
        api().setMaxUploadSpeed(capBps);
    }

    // Releases the restore; returns the release time once NODES_CURRENT was reached.
    Clock::time_point release()
    {
        const auto t0 = Clock::now();
        printLine("[R6775_STAGE] cell=" + mCell + " arm=legacy RELEASE");
        if (mHold)
        {
            mHold->release();
        }
        const bool current = ::SdkTest::WaitFor(
            [this]()
            {
                api().retryPendingConnections();
                return mT.mApi[0].lastEventsContain(::mega::MegaEvent::EVENT_NODES_CURRENT);
            },
            120000);
        EXPECT_TRUE(current) << invalidStaging("NODES_CURRENT not reached within 120 s");
        return t0;
    }

    // Validity gate: every staged file restored (listed) or already completed; records the
    // restored tags and the progress each restored transfer kept.
    bool waitValid(const int timeoutSeconds)
    {
        const auto t0 = Clock::now();
        std::size_t matched = 0;
        while (msSince(t0) < timeoutSeconds * 1000LL)
        {
            std::map<std::string, UploadState> ups;
            matched = 0;
            if (fetchUploadsByName(api(), ups, 10))
            {
                for (auto& f: mFiles)
                {
                    if (const auto it = ups.find(f.name); it != ups.end())
                    {
                        f.tag = it->second.tag;
                        f.kept = f.kept < 0 ? it->second.confirmed : f.kept;
                        ++matched;
                    }
                    else if (mFinish->completedOk(f.name))
                    {
                        f.tag = mFinish->finish(f.name)->tag;
                        ++matched;
                    }
                }
            }
            if (matched == mFiles.size())
            {
                long long quit = 0;
                long long kept = 0;
                for (const auto& f: mFiles)
                {
                    quit += std::max<long long>(0, f.progressAtQuit);
                    kept += std::max<long long>(0, f.kept);
                }
                printLine("[R6775_STAGE] cell=" + mCell + " arm=legacy VALID tMs=" +
                          std::to_string(msSince(t0)) + " quitPointBytes=" + std::to_string(quit) +
                          " keptBytes=" + std::to_string(kept));
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ADD_FAILURE() << invalidStaging("only " + std::to_string(matched) + "/" +
                                        std::to_string(mFiles.size()) + " files restored");
        return false;
    }

    void cleanup()
    {
        if (mCleaned)
        {
            return;
        }
        mCleaned = true;
        mHold.reset();
        if (!mT.megaApi.empty() && mT.megaApi[0])
        {
            if (mFinish)
            {
                mT.megaApi[0]->removeTransferListener(mFinish.get());
            }
            if (!mKeepState)
            {
                mT.megaApi[0]->setMaxUploadSpeed(-1);
                (void)mT.synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
                if (mFolder != ::mega::INVALID_HANDLE)
                {
                    std::unique_ptr<::mega::MegaNode> n{mT.megaApi[0]->getNodeByHandle(mFolder)};
                    if (n)
                    {
                        (void)mT.doDeleteNode(0, n.get());
                    }
                }
            }
        }
        if (mLocalCreated && !mKeepState)
        {
            for (const auto& f: mFiles)
            {
                std::error_code ignored;
                fs::remove(f.path, ignored);
            }
        }
    }

private:
    bool pauseByTag(const int tag, const bool pause)
    {
        ::RequestTracker rt(&api());
        api().pauseTransferByTag(tag, pause, &rt);
        return rt.waitForResult(60) == ::mega::API_OK;
    }

    ::SdkTest& mT;
    std::string mCell;
    std::string mStamp;
    std::vector<LegacyFile> mFiles;
    std::string mFolderName;
    ::mega::MegaHandle mFolder = ::mega::INVALID_HANDLE;
    std::unique_ptr<TransferRecorder> mFinish;
    std::unique_ptr<ScCatchupHold> mHold;
    bool mLocalCreated = false;
    ::m_off_t mPre = 0;
    bool mKeepState = false;
    bool mCleaned = false;
};

void runLegacyGRestore(::SdkTest& t)
{
    const std::string cell = "G_Restore";
    const std::string phase = envStr("R6775_PHASE", "both");
    const std::string twin = envStr("R6775_TWIN", "restore");
    const int n = static_cast<int>(envInt("R6775_N", 25));
    const int c = static_cast<int>(envInt("R6775_C", 8));
    const auto s = static_cast<std::size_t>(envInt("R6775_S_MIB", 24)) * kMiB;
    const auto pre = static_cast<std::size_t>(envInt("R6775_PRE_MIB", 5)) * kMiB;
    const int w = static_cast<int>(envInt("R6775_W_S", 480));
    const std::string arm = envStr("R6775_ARM", "legacy");
    const bool split = phase == "stage" || phase == "restore";
    ASSERT_TRUE((twin == "restore" && split) || (twin == "fresh" && phase == "both"))
        << "restore twin: R6775_PHASE=stage|restore; fresh twin: one process";
    printLine("[R6775_GCELL_PARAMS] cell=" + cell + " phase=" + phase + " twin=" + twin +
              " N=" + std::to_string(n) + " C=" + std::to_string(c) + " S=" + std::to_string(s) +
              " PRE=" + std::to_string(pre) + " W=" + std::to_string(w) + " arm=" + arm +
              " wsEngine=0");

    std::unique_ptr<SplitSession> sp;
    if (split)
    {
        const std::string dir = envStr("R6775_DIR");
        ASSERT_FALSE(dir.empty() || dir.front() != '/') << "R6775_DIR must be absolute";
        sp = std::make_unique<SplitSession>(t, fs::path{dir});
        ASSERT_NO_FATAL_FAILURE(sp->configure(phase == "stage"));
    }
    else
    {
        ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    }

    ::mega::test::integrity::IntegrityConfig integrityCfg;
    integrityCfg.level = ::mega::test::integrity::IntegrityLevel::Download;
    integrityCfg.downloadCap = 1;
    ::mega::test::integrity::UploadIntegrityOracle integrity(cell, integrityCfg);
    LegacyRestoreDriver d(t, cell, n, s);

    if (phase == "stage")
    {
        const fs::path files = sp->dir() / "files";
        std::error_code ec;
        fs::create_directories(files, ec);
        ASSERT_NO_FATAL_FAILURE(d.prepare(files));
        ASSERT_NO_FATAL_FAILURE(d.stage());
        ASSERT_NO_FATAL_FAILURE(d.fill(static_cast<::m_off_t>(pre))); // also resumes every file
        ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
        ASSERT_NO_FATAL_FAILURE(d.writeStageState(sp->dir()));
        d.hardQuit();
        sp->keep();
        printLine("[R6775_GCELL] cell=" + cell + " arm=" + arm +
                  " phase=stage staged=" + std::to_string(n));
        return;
    }

    Clock::time_point tStart;
    ProcMem atRelease;
    std::unique_ptr<ComparableAxesSampler> axes;
    if (twin == "restore")
    {
        std::string session;
        ASSERT_TRUE(d.readStageState(sp->dir(), session)) << "no staged state in R6775_DIR";
        ASSERT_NO_FATAL_FAILURE(d.relaunch(session.c_str()));
        ASSERT_NO_FATAL_FAILURE(d.apply(c, -1));
        atRelease = readProcMem();
        axes = std::make_unique<ComparableAxesSampler>(d.api(), cell);
        axes->start();
        tStart = d.release();
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(d.waitValid(60));
    }
    else
    {
        ASSERT_NO_FATAL_FAILURE(d.prepare(fs::current_path()));
        ASSERT_NO_FATAL_FAILURE(d.apply(c, -1));
        resetPeakRss();
        atRelease = readProcMem();
        axes = std::make_unique<ComparableAxesSampler>(d.api(), cell);
        axes->start();
        tStart = Clock::now();
        ASSERT_NO_FATAL_FAILURE(d.startAll());
    }

    const auto names = d.names();
    while (msSince(tStart) < w * 1000LL && d.finishes().completed(names) < names.size())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    const auto tAllDone = Clock::now();
    axes->stop();
    const ProcMem atEnd = readProcMem();

    std::vector<std::pair<std::size_t, Clock::time_point>> done;
    long long bytes = 0;
    bool moOk = true;
    std::string moDetail;
    for (std::size_t i = 0; i < d.files().size(); ++i)
    {
        const auto& f = d.files()[i];
        const auto fin = d.finishes().finish(f.name);
        if (!fin || fin->error != ::mega::API_OK)
        {
            (void)integrity.recordMissing(f.path, "not_completed");
            moOk = false;
            moDetail += " " + f.name + " not completed";
            continue;
        }
        done.emplace_back(i, fin->when);
        bytes += static_cast<long long>(f.size) - std::max<long long>(0, f.progressAtQuit);
        std::unique_ptr<::mega::MegaNode> node{d.api().getNodeByHandle(fin->node)};
        const auto v = integrity.verify(d.api(), node.get(), f.path);
        if (!v.ok)
        {
            moOk = false;
            moDetail += " " + f.name + ": " + v.reason;
        }
    }
    integrity.logSummary();
    moOk = moOk && integrity.runOk();
    const auto first = d.finishes().firstCompletion(names);
    const long long ttfcMs =
        first ? std::chrono::duration_cast<std::chrono::milliseconds>(*first - tStart).count() : -1;

    RrRow row;
    row.rrCell = envStr("R6775_RR_CELL", "GRestore");
    row.twin = twin;
    row.phase = phase;
    row.cell = cell;
    row.arm = arm;
    row.n = n;
    row.c = c;
    row.s = s;
    row.pre = pre;
    row.durationMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(tAllDone - tStart).count();
    row.bytes = bytes;
    row.completed = done.size();
    row.ttfcMs = ttfcMs;
    row.kendallTau = kendallTau(done);
    row.atRelease = atRelease;
    row.atEnd = atEnd;
    row.axes = axes->summary();
    row.mo = moOk;
    row.wsEngine = false; // every WS axis is a structural 0
    for (const auto& f: d.files())
    {
        row.quitPointBytes.push_back(twin == "restore" ? std::max<long long>(0, f.progressAtQuit) :
                                                         0);
    }
    row.quitPointTarget = ::mega::test::rrbench::quitPointWindow(static_cast<::m_off_t>(pre),
                                                                 static_cast<::m_off_t>(s))
                              .lo;
    writeRow(row);

    std::ostringstream summary;
    summary << "[R6775_VERDICT] cell=" << cell << (twin == "fresh" ? "_fresh" : "")
            << " verdict=RECORDED arm=" << arm << " completed=" << done.size() << "/" << n
            << " ttfcMs=" << ttfcMs << " wallMs=" << row.durationMs
            << " activeFilesMax=" << row.axes.activeFilesMax
            << " filesWithProgressMax=" << row.axes.filesWithProgressMax
            << " connsInUseMax=" << row.axes.connsInUseMax << " mo=" << (moOk ? "ok" : "FAIL");
    printLine(summary.str());
    EXPECT_TRUE(moOk) << "MO:" << moDetail;
}

} // namespace

class SdkRrLegacyTest: public SdkTest
{};

TEST_F(SdkRrLegacyTest, G_Restore)
{
    LOG_info << "___TEST SdkRrLegacyTest.G_Restore___";
    if (!kHttpUploadBuild)
    {
        GTEST_SKIP() << "HTTP arm of the RR family: needs a build without MEGA_USE_WSUPLOAD";
    }
    if (!kTestHooks)
    {
        GTEST_SKIP() << "needs test hooks";
    }
    if (envStr("R6775_LOCAL") != "1")
    {
        GTEST_SKIP() << "local-only: shaped/two-process";
    }
    runLegacyGRestore(*this);
}
