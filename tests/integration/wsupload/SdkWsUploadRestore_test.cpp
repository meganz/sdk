/**
 * @file SdkWsUploadRestore_test.cpp
 * @brief SDK-6775 restore / admission cells of restored WS uploads (SdkWsUploadRestoreTest).
 *
 * E1SnapshotSmoke (CI-safe, no shaping): a fresh upload while the E1 snapshot is sampled. It checks
 * the seams themselves: E1 is found, with at least one class pool and the admission variant the
 * product was built with, the product's urlh equals the harness's, the high-water
 * marks were folded, and the restart oracle's key checks hold on the node: the key fingerprint E1
 * took at the pick equals the one derived from the node key, key and IV are non-zero, and the
 * strict meta-MAC and a download (UploadIntegrityOracle, SDK-6820) pass.
 *
 * Every cell needs the debug test hooks and skips in hooks-off builds.
 */

#include "env_var_accounts.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "mega/transfer/ws/ws_pinned_admission.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/ScopedUploadSpeedLimit.h"
#include "wsupload/headers/SdkWsUploadTest.h"
#include "wsupload/headers/WsRestoreCapabilities.h"
#include "wsupload/headers/WsRestoreCellsA.h"
#include "wsupload/headers/WsRestoreCellsB.h"
#include "wsupload/headers/WsRestoreHarness.h"
#include "wsupload/headers/WsUploadDebugHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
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

using ::mega::MegaApi;
using ::mega::MegaNode;

class SdkWsUploadRestoreTest: public SdkWsUploadTest
{
protected:
    void TearDown() override
    {
#ifndef NDEBUG
        // A leaked SDK-6775 hook (an armed URL seam above all) would change the next cell.
        ::mega::test::wsupload::restore::clearRestoreHooks();
#endif
        SdkWsUploadTest::TearDown();
    }
};

TEST_F(SdkWsUploadRestoreTest, E1SnapshotSmoke)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.E1SnapshotSmoke___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    using namespace ::mega::test::wsupload::restore;
    static const std::string kCell = "E1SnapshotSmoke";
    constexpr size_t kFileSize = 12 * 1024 * 1024;

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    MegaApi& api = *megaApi[0];

    // The oracle first (it owns the SDK log output for the MAC-gap watch), then the echo.
    RestartOracle ro(kCell);
    ScopedWsCellLogEcho echo(kCell, /*forwardToMacGapWatch=*/true);
    ASSERT_TRUE(resetHighWaterMarks(api)) << "client thread did not answer";

    const std::string name =
        "r6775_e1smoke_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const fs::path localPath = fs::absolute(u8path_compat(name));
    sdk_test::createRandomFile(localPath, kFileSize);
    auto removeLocal = ::mega::makeScopedDestructor(
        [&localPath]()
        {
            std::error_code ignore;
            fs::remove(localPath, ignore);
        });
    auto cancelTransfers = ::mega::makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
        });

    WsgCensus census(api, kCell);
    census.start();

    std::unique_ptr<MegaNode> root{api.getRootNode()};
    ASSERT_TRUE(root) << "no root node";
    TransferTracker ut(&api);
    ::mega::MegaUploadOptions options;
    options.mtime = ::mega::MegaUploadOptions::INVALID_CUSTOM_MOD_TIME;
    // 2 MiB/s (about 6 s for the file): the upload spans many checkPools passes, so a pass sees a
    // chunk in flight (hwmFilesWithBytesInFlight) also on a loaded agent.
    ::mega::test::wsupload::ScopedUploadSpeedLimit cap(api, 2 * 1024 * 1024);
    api.startUpload(name, root.get(), nullptr, &options, &ut);

    // E1 while the upload runs: the file once its key and IV were snapshotted at the pick.
    Snapshot during;
    int tag = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!tag && !ut.finished && std::chrono::steady_clock::now() < deadline)
    {
        Snapshot s;
        if (fetchRestoreSnapshot(api, s, 5) && s.found)
        {
            for (const auto& f: s.files)
            {
                if (f.keySnapshotted && f.size == static_cast<m_off_t>(kFileSize))
                {
                    ro.recordBefore(f);
                    tag = f.tag;
                    during = s;
                    break;
                }
            }
        }
        if (!tag)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    ASSERT_EQ(ut.waitForResult(600), ::mega::API_OK) << "the upload did not complete";
    census.stop();
    ASSERT_NE(tag, 0) << "E1 never showed the upload's file after its pick";

    // E1 seams.
    ASSERT_TRUE(during.found);
    EXPECT_EQ(during.admissionVariant, ::mega::ws::PinnedAdmissionTable::kVariant)
        << "E1 does not report the product's admission variant";
    unsigned classPools = 0;
    for (const auto& p: during.pools)
    {
        classPools += p.pinned ? 0 : 1;
        EXPECT_EQ(p.urlh, urlHash8(p.url)) << "product and harness urlh differ";
        EXPECT_FALSE(p.admitted);
        EXPECT_FALSE(p.waiting);
    }
    EXPECT_GE(classPools, 1u) << "E1 shows no size-class pool";
    EXPECT_FALSE(during.bounds.empty()) << "E1 shows no size-class bounds";
    const Snapshot::File* file = findFileByTag(during, tag);
    ASSERT_NE(file, nullptr);
    EXPECT_FALSE(file->hinted) << "a fresh upload has no session URL hint";
    EXPECT_FALSE(file->admissionHeld);
    EXPECT_FALSE(file->keyZero) << "zero transfer key at the pick";
    EXPECT_FALSE(file->ivZero) << "zero CTR IV at the pick";
    EXPECT_EQ(file->keyFp.size(), 8u);

    // High-water marks, folded by checkPools since the reset.
    Snapshot after;
    ASSERT_TRUE(fetchRestoreSnapshot(api, after, 10) && after.found);
    EXPECT_GT(after.hwm.passes, 0u) << "checkPools folded no high-water mark";
    EXPECT_GE(after.hwm.hwmClassPools, 1u);
    EXPECT_GE(after.hwm.hwmOpenConnsClass, 1u);
    EXPECT_GE(after.hwm.hwmFilesWithBytesInFlight, 1u);
    EXPECT_EQ(after.hwm.hwmPinnedSending, 0u) << "a fresh upload uses no pinned pool";
    EXPECT_EQ(after.hwm.hwmAdmittedPerClass, 0u);

    // Restart-oracle key checks on the node (no restart here: "before" vs the node).
    std::unique_ptr<MegaNode> node{api.getNodeByHandle(ut.resultNodeHandle)};
    ASSERT_TRUE(node) << "uploaded node not found";
    const auto verdict = ro.check(api, tag, node.get(), localPath);
    EXPECT_TRUE(verdict.ok) << verdict.toString();
    const auto run = ro.finish();
    EXPECT_TRUE(run.ok) << run.toString();

    const auto summary = census.summary();
    EXPECT_GE(summary.samples, 1u) << "the [WSG] census took no sample";
    EXPECT_EQ(summary.maxPinnedSending, 0u);
    // Any failed assertion of the cell (the HWM and E1 checks above included) is not a PASS.
    logVerdict(kCell,
               verdict.ok && run.ok && !::testing::Test::HasFailure() ? VerdictClass::Pass :
                                                                        VerdictClass::UnexpectedRed,
               "keyFp=" + file->keyFp + " classPools=" + std::to_string(classPools) +
                   " census=" + std::to_string(summary.samples) +
                   " pinnedProbe=" + std::to_string(::mega::test::wsupload::kHasSdk6515Pin));
#endif
}

// =============================================================================================
// Restore / growth / admission cells (SDK-6775)
//
// Every cell computes the same criteria on every arm; R6775_ARM (a0 | a0r | a1 | a2m | a2,
// default a2) only selects the registered outcome printed on the verdict line. Files are staged
// in session 1 on distinct pool URLs (C=1 under a cap, one forced pool refresh per URL), the app
// hard-quits (no logout) and relaunches on the same cache under a held sc catch-up, then C and
// the cap are applied and the restore is released.
// =============================================================================================

#ifndef NDEBUG
namespace
{

using namespace ::mega::test::wsupload::restore;
using namespace ::mega::test::wsupload::restore::cellsa;
namespace cb = ::mega::test::wsupload::restore::cellsb;
using ::mega::test::wsupload::makeDefaultUploadOptions;
using ::mega::test::wsupload::runOnClientThreadWithResult;
using ::mega::test::wsupload::WsUploadTransferSnapshot;

constexpr long long kCap4MiB = 4LL * 1024 * 1024;

std::vector<FileSpec> distinctFiles(const int n, const std::size_t size)
{
    std::vector<FileSpec> out;
    for (int i = 0; i < n; ++i)
    {
        out.push_back(FileSpec{size, i, false});
    }
    return out;
}

// Size classes of the restored files, from E1's per-file class (fallback: distinct sizes).
class ClassCounter
{
public:
    void note(const Snapshot& s, const std::set<int>& tags)
    {
        for (const auto& f: s.files)
        {
            if (f.cls >= 0 && tags.count(f.tag))
            {
                mClasses.insert(f.cls);
            }
        }
    }

    unsigned count(const std::vector<StagedFile>& files) const
    {
        if (!mClasses.empty())
        {
            return static_cast<unsigned>(mClasses.size());
        }
        std::set<std::size_t> sizes;
        for (const auto& f: files)
        {
            sizes.insert(f.spec.size);
        }
        return static_cast<unsigned>(std::max<std::size_t>(1, sizes.size()));
    }

private:
    std::set<int> mClasses;
};

std::set<int> restoredTags(const std::vector<StagedFile>& files)
{
    std::set<int> tags;
    for (const auto& f: files)
    {
        tags.insert(f.tag);
    }
    return tags;
}

std::string hwmString(const ::mega::ws::UploadEngine::RestoreHwmForTesting& h)
{
    std::ostringstream o;
    o << "hwmPinnedUrlsWithWork=" << h.hwmPinnedUrlsWithWork
      << " hwmPinnedSending=" << h.hwmPinnedSending
      << " hwmAdmittedPerClass=" << h.hwmAdmittedPerClass
      << " hwmHeadsPerClass=" << h.hwmHeadsPerClass
      << " hwmOpenConnsPinned=" << h.hwmOpenConnsPinned
      << " hwmOpenConnsTotal=" << h.hwmOpenConnsTotal
      << " hwmPoolsWithOpenConns=" << h.hwmPoolsWithOpenConns
      << " hwmFilesWithBytesInFlight=" << h.hwmFilesWithBytesInFlight
      << " hwmRetiringPoolsWithWork=" << h.hwmRetiringPoolsWithWork << " passes=" << h.passes;
    return o.str();
}

// ---------------------------------------------------------------------------------------------
// I1 family and the census: restore N files, observe the fan-out and (optionally) retirement.
// ---------------------------------------------------------------------------------------------

struct FanoutCell
{
    std::string cell;
    Expectation expect;
    std::vector<FileSpec> files;
    int conns = 8;
    long long capBps = kCap4MiB;
    int observeS = 300; // from VALID
    long long shortGateMs =
        0; // I1: >= 10 s (10 census samples) between VALID and the 1st completion
    bool fanoutCriterion = true; // distinct pinned URLs sending <= classes, admitted/class <= 1
    bool censusCriterion =
        false; // census: pinned pools sending <= classes, their OPEN conns <= C/class
    bool d6 = false; // completed pinned pool: 0 OPEN connections <= 7 s after its completion frame
    int refreshEveryS = 0; // S2 forced refresh period (I1r)
    bool refreshAfterCompletion = false; // one S2 refresh 2 s after each completion frame (I1r)
    bool siblingGuard = false; // I1s: same-URL siblings keep their URL; the pool is not retired
    bool mo = false;
};

void runFanoutCell(::SdkTest& t, const FanoutCell& c)
{
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(c.cell);
    ScopedWsCellLogEcho echo(c.cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    EngineEventCounter events;
    CompletionFrameClock frames;
    RestoreDriver d(t, c.cell, c.files);
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(c.conns, c.capBps));
    ASSERT_TRUE(resetHighWaterMarks(d.api())) << "client thread did not answer";
    WsgCensus census(d.api(), c.cell);
    census.start();
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    const auto tValid = Clock::now();
    const auto deadline = tValid + std::chrono::seconds(c.observeS);
    const auto names = d.names();
    const auto tags = restoredTags(d.files());

    // The sibling group (I1s): the first group with two files.
    std::string siblingUrlh;
    std::vector<std::string> siblingNames;
    for (std::size_t i = 0; i + 1 < d.files().size(); ++i)
    {
        if (d.files()[i].spec.group == d.files()[i + 1].spec.group)
        {
            siblingUrlh = d.files()[i].urlh;
            siblingNames = {d.files()[i].name, d.files()[i + 1].name};
            break;
        }
    }

    D6Tracker d6(frames);
    ClassCounter classes;
    unsigned maxOpenSendingPinned = 0;
    std::vector<std::string> siblingViolations;
    std::set<std::uint32_t> refreshedAfter;
    auto nextRefresh = tValid + std::chrono::seconds(c.refreshEveryS);
    unsigned forcedRefreshes = 0;
    bool noAdmissionChecked = false;
    Snapshot last;
    while (Clock::now() < deadline)
    {
        Snapshot s;
        if (fetchRestoreSnapshot(d.api(), s, 5) && s.found)
        {
            if (!noAdmissionChecked)
            {
                noAdmissionChecked = true;
                if (const auto why = noAdmissionReason(s))
                {
                    census.stop();
                    WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
                }
            }
            classes.note(s, tags);
            unsigned openSendingPinned = 0;
            for (const auto& p: s.pools)
            {
                openSendingPinned += (p.pinned && p.hasUploadingFile) ? p.openConns : 0;
            }
            maxOpenSendingPinned = std::max(maxOpenSendingPinned, openSendingPinned);
            if (c.d6)
            {
                d6.note(s);
            }
            if (c.siblingGuard && !siblingUrlh.empty())
            {
                const auto snaps = snapshotsByName(d.api(), 5);
                bool oneDone = false;
                bool otherLive = false;
                for (const auto& n: siblingNames)
                {
                    const bool done = d.finishes().finish(n).has_value();
                    oneDone = oneDone || done;
                    otherLive = otherLive || !done;
                    const auto it = snaps.find(n);
                    if (!done && it != snaps.end() &&
                        urlHash8(it->second.serializedWsSessionUrl) != siblingUrlh)
                    {
                        siblingViolations.push_back(n + " moved to another URL");
                    }
                }
                if (oneDone && otherLive)
                {
                    const auto* p = pinnedPoolOfUrlh(s, siblingUrlh);
                    if (!p || p->retiring)
                    {
                        siblingViolations.push_back("shared pool retired while a sibling was live");
                    }
                }
            }
            last = std::move(s);
        }
        const auto now = Clock::now();
        if (c.refreshEveryS > 0 && now >= nextRefresh)
        {
            forcedRefreshes += forceRefreshPools(d.api(), 10) ? 1u : 0u;
            nextRefresh += std::chrono::seconds(c.refreshEveryS);
        }
        if (c.refreshAfterCompletion)
        {
            for (const auto& [fileno, when]: frames.frames())
            {
                if (now - when >= std::chrono::seconds(2) && refreshedAfter.insert(fileno).second)
                {
                    forcedRefreshes += forceRefreshPools(d.api(), 10) ? 1u : 0u;
                }
            }
        }
        const bool allDone = d.finishes().completed(names) == names.size();
        if (allDone && (!c.d6 || d6.settled()))
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(c.d6 ? 250 : 1000));
    }
    census.stop();
    Snapshot fin;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), fin, 10) && fin.found) << "E1 not found at the end";

    const auto first = d.finishes().firstCompletion(names);
    const long long ttfcMs =
        first ? std::chrono::duration_cast<std::chrono::milliseconds>(*first - tValid).count() : -1;
    if (c.shortGateMs > 0 && first && ttfcMs < c.shortGateMs)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::Short,
                                "first completion " + std::to_string(ttfcMs) +
                                    " ms after VALID: fewer than 10 samples");
    }

    const unsigned nClasses = classes.count(d.files());
    const auto& h = fin.hwm;
    const bool fanoutRed = h.hwmPinnedUrlsWithWork > nClasses || h.hwmAdmittedPerClass > 1;
    const bool censusRed = h.hwmPinnedSending > nClasses ||
                           maxOpenSendingPinned > static_cast<unsigned>(c.conns) * nClasses;
    std::string d6Detail;
    const bool d6Red = c.d6 && d6.red(d6Detail);
    // No yield is registered here: a yield is reported as such, not as the bound it would breach.
    const auto yields = cb::yieldReleases(echo);
    const bool registeredRed = (c.fanoutCriterion && fanoutRed) ||
                               (c.censusCriterion && censusRed) || d6Red || !yields.empty();

    MoResult mo;
    if (c.mo)
    {
        mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo);
    }
    const auto sum = census.summary();
    std::ostringstream detail;
    detail << "classes=" << nClasses << " C=" << c.conns << " " << hwmString(h)
           << " maxOpenSendingPinned=" << maxOpenSendingPinned
           << " censusMaxPinnedSending=" << sum.maxPinnedSending
           << " censusMaxOpenPinnedWaiting=" << sum.maxOpenPinnedWaiting
           << " samples=" << sum.samples << " completed=" << d.finishes().completed(names) << "/"
           << names.size() << " ttfcMs=" << ttfcMs << " fires=" << events.fires()
           << " invalidations=" << events.invalidations() << " forcedRefreshes=" << forcedRefreshes
           << (c.d6 ? " " + d6Detail : "")
           << (c.siblingGuard ? " siblingViolations=" + std::to_string(siblingViolations.size()) :
                                "")
           << (c.mo ? " mo=" + std::string(mo.ok ? "ok" : "FAIL") : "") << " "
           << cb::yieldGateText(yields);
    const bool registered = reportVerdict(c.cell, c.expect, registeredRed, detail.str());
    EXPECT_TRUE(registered) << c.cell << ": not the registered outcome: " << detail.str();
    EXPECT_TRUE(siblingViolations.empty())
        << "sibling guard: " << (siblingViolations.empty() ? "" : siblingViolations.front());
    EXPECT_TRUE(!c.mo || mo.ok) << "MO: " << mo.str();
}

// ---------------------------------------------------------------------------------------------
// I1p: paused (and, with admission, waiting) restored pools hold no connection and <= 1 thread.
// ---------------------------------------------------------------------------------------------

void runI1p(::SdkTest& t)
{
    const std::string cell = "I1p";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    auto specs = distinctFiles(4, 64 * kMiB);
    specs[2].pauseBeforeQuit = true;
    specs[3].pauseBeforeQuit = true;
    RestoreDriver d(t, cell, specs);
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.pauseFlagged());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, kCap4MiB));
    WsgCensus census(d.api(), cell);
    census.start();
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    std::set<std::string> pausedUrlh;
    for (const auto& f: d.files())
    {
        if (f.spec.pauseBeforeQuit)
        {
            pausedUrlh.insert(f.urlh);
        }
    }
    unsigned worstOpen = 0;
    unsigned worstThreads = 0;
    unsigned idlePoolsSeen = 0;
    unsigned samples = 0;
    const auto t0 = Clock::now();
    while (msSince(t0) < 30000)
    {
        Snapshot s;
        if (fetchRestoreSnapshot(d.api(), s, 5) && s.found)
        {
            if (samples++ == 0)
            {
                if (const auto why = noAdmissionReason(s))
                {
                    census.stop();
                    WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
                }
            }
            unsigned idle = 0;
            for (const auto& p: s.pools)
            {
                if (!p.pinned || p.retiring || !(pausedUrlh.count(p.urlh) || p.waiting))
                {
                    continue;
                }
                ++idle;
                worstOpen = std::max(worstOpen, p.openConns);
                worstThreads = std::max(worstThreads, p.activeThreads);
            }
            idlePoolsSeen = std::max(idlePoolsSeen, idle);
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    census.stop();
    const bool red = worstOpen > 0 || worstThreads > 1;
    const std::string detail = "pausedFiles=" + std::to_string(pausedUrlh.size()) +
                               " idlePoolsSeen=" + std::to_string(idlePoolsSeen) +
                               " worstOpen=" + std::to_string(worstOpen) +
                               " worstThreads=" + std::to_string(worstThreads) +
                               " samples=" + std::to_string(samples);
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail)) << detail;
}

// ---------------------------------------------------------------------------------------------
// I6 (tracking): fresh session, one forced refresh after each file binds.
// ---------------------------------------------------------------------------------------------

// Non-regression ceilings: today's measured maxima (6 files in flight, 6 retiring pools with work:
// every forced refresh, the last one included, retires the pool of a file still sending). The
// strict bound replaces them once a structural fix lands.
constexpr unsigned kI6CeilingFilesInFlight = 6;
constexpr unsigned kI6CeilingRetiringWithWork = 6;

void runI6(::SdkTest& t)
{
    const std::string cell = "I6";
    constexpr int kFiles = 6;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    ::mega::MegaApi& api = *t.megaApi[0];
    ASSERT_TRUE(setMaxConnections(api, 1));
    api.setMaxUploadSpeed(-1);
    std::vector<std::string> names;
    std::vector<fs::path> paths;
    const std::string stamp = std::to_string(Clock::now().time_since_epoch().count());
    for (int i = 0; i < kFiles; ++i)
    {
        names.push_back("r6775_I6_" + stamp + "_" + std::to_string(i) + ".bin");
        paths.push_back(fs::absolute(u8path_compat(names.back())));
        sdk_test::createRandomFile(paths.back(), 64 * kMiB);
    }
    TransferRecorder finishes;
    api.addTransferListener(&finishes);
    auto cleanup = ::mega::makeScopedDestructor(
        [&t, &api, &finishes, &paths]()
        {
            api.removeTransferListener(&finishes);
            (void)t.synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
            for (const auto& p: paths)
            {
                std::error_code ignore;
                fs::remove(p, ignore);
            }
        });
    ASSERT_TRUE(resetHighWaterMarks(api));
    std::unique_ptr<::mega::MegaNode> root{api.getRootNode()};
    ASSERT_TRUE(root);
    auto options = makeDefaultUploadOptions();
    const auto t0 = Clock::now();
    unsigned refreshes = 0;
    for (int i = 0; i < kFiles; ++i)
    {
        api.startUpload(names[static_cast<std::size_t>(i)], root.get(), nullptr, &options, nullptr);
        // Every poll also re-arms a class pool a refresh left without a worker (I6 runs at 1).
        const bool bound = ::SdkTest::WaitFor(
            [&api, &names, &finishes, &cell, i]()
            {
                (void)rearmClassPools(api, "[R6775_I6]", cell, static_cast<std::size_t>(i), 1);
                const auto& n = names[static_cast<std::size_t>(i)];
                const auto snaps = snapshotsByName(api, 5);
                const auto it = snaps.find(n);
                return finishes.finish(n).has_value() ||
                       (it != snaps.end() && !it->second.serializedWsSessionUrl.empty());
            },
            60000);
        ASSERT_TRUE(bound) << "file " << i << " never bound";
        refreshes += forceRefreshPools(api, 10) ? 1u : 0u;
    }
    const bool done = ::SdkTest::WaitFor(
        [&finishes, &names]()
        {
            return finishes.completed(names) == names.size();
        },
        900000);
    Snapshot fin;
    ASSERT_TRUE(fetchRestoreSnapshot(api, fin, 10) && fin.found);
    const auto& h = fin.hwm;
    const bool strictRed = h.hwmFilesWithBytesInFlight > 1 || h.hwmRetiringPoolsWithWork > 0;
    const std::string detail = "files=" + std::to_string(kFiles) +
                               " completed=" + std::to_string(finishes.completed(names)) +
                               " forcedRefreshes=" + std::to_string(refreshes) +
                               " wallMs=" + std::to_string(msSince(t0)) + " " + hwmString(h);
    EXPECT_TRUE(done) << "uploads did not complete in 900 s: " << detail;
    EXPECT_TRUE(reportVerdict(cell, Expectation{'T', 'T', 'T', 'T'}, strictRed, detail));
    EXPECT_LE(h.hwmFilesWithBytesInFlight, kI6CeilingFilesInFlight)
        << "above today's ceiling: " << detail;
    EXPECT_LE(h.hwmRetiringPoolsWithWork, kI6CeilingRetiringWithWork)
        << "above today's ceiling: " << detail;
}

// ---------------------------------------------------------------------------------------------
// I7 / I7p / I7r: a paused, bound upload must not drive pool refreshes for 75 s.
// ---------------------------------------------------------------------------------------------

enum class PausedVariant
{
    Fresh, // I7: class pool
    Pinned, // I7p: restored pinned pool
    ParkedResend, // I7r: paused right after a forced close with chunks in flight
};

void runPausedRefreshCell(::SdkTest& t, const std::string& cell, const PausedVariant v)
{
    constexpr std::size_t kSize = 64 * kMiB;
    constexpr long long kMinConfirmed = 5LL * 1024 * 1024;
    constexpr int kPauseS = 75;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, {FileSpec{kSize, 0, false}});
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    StagedFile& f = d.files().front();
    ::mega::MegaApi* api = &d.api();
    const long long runCap = v == PausedVariant::ParkedResend ? 1024 * 1024 : 2 * 1024 * 1024;
    if (v == PausedVariant::Pinned)
    {
        ASSERT_NO_FATAL_FAILURE(d.stage());
        ASSERT_NO_FATAL_FAILURE(d.fill(kMinConfirmed, 4000000));
        ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
        ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
        api = &d.api();
        ASSERT_NO_FATAL_FAILURE(d.apply(8, runCap));
        d.release();
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(d.waitValid(60));
    }
    else
    {
        ASSERT_TRUE(setMaxConnections(*api, v == PausedVariant::ParkedResend ? 2 : 8));
        api->setMaxUploadSpeed(runCap);
        std::unique_ptr<::mega::MegaNode> folderNode{api->getNodeByHandle(d.folder())};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        api->startUpload(path_u8string(f.path), folderNode.get(), nullptr, &options, nullptr);
    }

    // Bound, key snapshotted, >= 5 MiB confirmed (pinned: advancing past the restored point).
    const long long needed = v == PausedVariant::Pinned ?
                                 f.progressAtQuit + static_cast<long long>(kMiB) :
                                 kMinConfirmed;
    Snapshot::File picked;
    std::string poolUrl;
    const bool ready = ::SdkTest::WaitFor(
        [&]()
        {
            const auto snaps = snapshotsByName(*api, 5);
            const auto it = snaps.find(f.name);
            Snapshot s;
            if (it == snaps.end() || it->second.progressCompleted < needed ||
                !fetchRestoreSnapshot(*api, s, 5) || !s.found)
            {
                return false;
            }
            const auto* e = findFileByTag(s, it->second.tag);
            if (!e || !e->bound || !e->keySnapshotted)
            {
                return false;
            }
            f.tag = it->second.tag;
            picked = *e;
            for (const auto& p: s.pools)
            {
                if (p.urlh == e->urlh && !p.retiring)
                {
                    poolUrl = p.url;
                }
            }
            return !poolUrl.empty();
        },
        120000);
    ASSERT_TRUE(ready) << "the upload never became bound with " << needed << " bytes confirmed";
    if (v != PausedVariant::Pinned)
    {
        ro.recordBefore(picked);
    }
    else if (const auto rec = restored.find(f.tag))
    {
        ro.recordBefore(*rec);
    }
    Snapshot s0;
    ASSERT_TRUE(fetchRestoreSnapshot(*api, s0, 10) && s0.found);
    if (const auto why = noAdmissionReason(s0))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    const auto url0 = snapshotsByName(*api, 10)[f.name].serializedWsSessionUrl;
    const auto count0 = s0.refreshPoolsCount;

    unsigned forcedCloses = 0;
    if (v == PausedVariant::ParkedResend)
    {
        // Acks swallowed so chunks stay in flight; pause; close every connection of the pool once
        // so its in-flight chunks are re-queued for the paused owner.
        ::mega::globalMegaTestHooks.wsUrlSeamHook.arm(poolUrl,
                                                      ::mega::WsUrlSeamHook::Mode::RecvSwallow);
        const bool inFlight = ::SdkTest::WaitFor(
            [&]()
            {
                Snapshot s;
                if (!fetchRestoreSnapshot(*api, s, 5) || !s.found)
                {
                    return false;
                }
                for (const auto& p: s.pools)
                {
                    for (const auto& cn: p.conns)
                    {
                        if (p.url == poolUrl && cn.inFlightChunks > 0)
                        {
                            return true;
                        }
                    }
                }
                return false;
            },
            15000);
        ASSERT_TRUE(pauseByTag(*api, f.tag, true));
        auto closed = std::make_shared<std::pair<std::mutex, std::set<const void*>>>();
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsConnForceCloseNow =
                [closed,
                 poolUrl](::mega::ws::WsConn* conn, ::mega::ws::WsPool*, const std::string& u)
            {
                if (u != poolUrl)
                {
                    return false;
                }
                std::lock_guard<std::mutex> lk(closed->first);
                return closed->second.insert(conn).second;
            };
        }
        std::this_thread::sleep_for(std::chrono::seconds(3));
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
        }
        ::mega::globalMegaTestHooks.wsUrlSeamHook.heal(poolUrl);
        {
            std::lock_guard<std::mutex> lk(closed->first);
            forcedCloses = static_cast<unsigned>(closed->second.size());
        }
        if (!inFlight || forcedCloses == 0)
        {
            WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged,
                                    "no chunk in flight (" + std::to_string(inFlight) +
                                        ") or no forced close (" + std::to_string(forcedCloses) +
                                        ")");
        }
    }
    else
    {
        ASSERT_TRUE(pauseByTag(*api, f.tag, true));
    }
    const auto tPause = Clock::now();
    while (msSince(tPause) < kPauseS * 1000LL)
    {
        std::this_thread::sleep_for(std::chrono::seconds(15));
        Snapshot s;
        if (fetchRestoreSnapshot(*api, s, 5) && s.found)
        {
            printLine("[R6775_PAUSE] cell=" + cell +
                      " tS=" + std::to_string(msSince(tPause) / 1000) +
                      " refreshes=" + std::to_string(s.refreshPoolsCount - count0));
        }
    }
    Snapshot s1;
    ASSERT_TRUE(fetchRestoreSnapshot(*api, s1, 10) && s1.found);
    const auto url1 = snapshotsByName(*api, 10)[f.name].serializedWsSessionUrl;
    const auto count1 = s1.refreshPoolsCount;

    ASSERT_TRUE(pauseByTag(*api, f.tag, false));
    api->setMaxUploadSpeed(-1);
    const bool done = ::SdkTest::WaitFor(
        [&d, &f]()
        {
            return d.finishes().finish(f.name).has_value();
        },
        240000);
    // RO "after": E1 at a re-pick, when the URL changed.
    MoResult mo =
        verifyRestoredFiles(*api, ro, d, v == PausedVariant::Pinned ? &restored : nullptr);
    const bool red = count1 > count0 || url1 != url0;
    std::ostringstream detail;
    detail << "refreshesDuringPause=" << (count1 - count0) << " urlKept=" << (url1 == url0)
           << " forcedCloses=" << forcedCloses << " completed=" << done
           << " mo=" << (mo.ok ? "ok" : "FAIL");
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail.str()))
        << detail.str();
    EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
}

// ---------------------------------------------------------------------------------------------
// I7f: a waiting pinned pool aged past POOLFRESHNESS must not refresh.
// ---------------------------------------------------------------------------------------------

void runI7f(::SdkTest& t)
{
    const std::string cell = "I7f";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    RestoreDriver d(t, cell, distinctFiles(2, 64 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, kCap4MiB));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    std::this_thread::sleep_for(std::chrono::seconds(2));
    // The second restored file: waiting with admission, eager without.
    const std::string agedUrl = d.files()[1].url;
    auto aged = std::make_shared<std::atomic<unsigned>>(0);
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPoolFreshnessAgeDs =
            [agedUrl, aged](const void* pool, ::mega::dstime& ageDs)
        {
            // Manager thread under uploadMutex: the pool is alive and its fields are stable.
            const auto* p = static_cast<const ::mega::ws::WsPool*>(pool);
            if (p && p->mPinned && p->mUrl == agedUrl)
            {
                ageDs = ::mega::ws::WsPoolMgr::POOLFRESHNESS + 100;
                aged->fetch_add(1);
            }
        };
    }
    auto clearHook = ::mega::makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsPoolFreshnessAgeDs = nullptr;
        });
    Snapshot s0;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s0, 10) && s0.found);
    if (const auto why = noAdmissionReason(s0))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    const auto tArm = Clock::now();
    std::this_thread::sleep_for(std::chrono::seconds(45));
    Snapshot s1;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s1, 10) && s1.found);
    const auto freshnessPinned = echo.lines("reason=freshness pinned=1", tArm).size();
    const auto refreshes = s1.refreshPoolsCount - s0.refreshPoolsCount;
    if (aged->load() == 0)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged,
                                "the freshness seam never saw the aged pinned pool");
    }
    const bool red = refreshes > 0 || freshnessPinned > 0;
    const std::string detail = "refreshesIn45s=" + std::to_string(refreshes) +
                               " freshnessPinnedLines=" + std::to_string(freshnessPinned) +
                               " seamHits=" + std::to_string(aged->load());
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail)) << detail;
}

// ---------------------------------------------------------------------------------------------
// R2a: the persisted lastaccesstime of a kept ws_session_url does not change across restores.
// The restore sets it in memory; a restored transfer keeps its priority, so the restore itself
// does not write it to the cache: any later write does (onStart, progress, a priority move).
// The cell forces one with moveTransferToLastByTag on a paused restored upload (A), which is
// never started between the restores, and compares A's persisted value at both restores.
// ---------------------------------------------------------------------------------------------

void runR2a(::SdkTest& t)
{
    const std::string cell = "R2a";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t,
                    cell,
                    {FileSpec{32 * kMiB, 0, /*pauseBeforeQuit=*/true},
                     FileSpec{32 * kMiB, 1, /*pauseBeforeQuit=*/true}});
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.pauseFlagged());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    std::vector<ScopedTransferRestoredRecorder::Record> recs;
    bool moved = false;
    for (int round = 0; round < 2; ++round)
    {
        ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
        ASSERT_NO_FATAL_FAILURE(d.apply(8, kCap4MiB));
        d.release();
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(d.waitValid(60));
        const int tagA = d.files().front().tag;
        std::optional<ScopedTransferRestoredRecorder::Record> rec;
        ASSERT_TRUE(::SdkTest::WaitFor(
            [&]()
            {
                rec = restored.find(tagA);
                return rec.has_value();
            },
            30000))
            << "no restore hook for the restored upload";
        recs.push_back(*rec);
        printLine("[R6775_R2A] round=" + std::to_string(round) +
                  " before=" + std::to_string(rec->lastAccessBefore) +
                  " after=" + std::to_string(rec->lastAccessAfter));
        if (round == 0)
        {
            // Persist A (still paused, never started) once after the restore.
            ::RequestTracker rt(&d.api());
            d.api().moveTransferToLastByTag(tagA, &rt);
            moved = rt.waitForResult(60) == ::mega::API_OK;
            ASSERT_TRUE(clientBarrier(d.api()));
        }
        // Let m_time() move on before the next restore.
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    Snapshot s;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s, 10) && s.found);
    if (const auto why = noAdmissionReason(s))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    if (!moved)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged, "moveTransferToLastByTag failed");
    }
    const bool red = recs[1].lastAccessBefore != recs[0].lastAccessBefore;

    for (const auto& f: d.files())
    {
        ASSERT_TRUE(pauseByTag(d.api(), f.tag, false));
    }
    d.api().setMaxUploadSpeed(-1);
    (void)::SdkTest::WaitFor(
        [&d]()
        {
            return d.finishes().completed(d.names()) == d.names().size();
        },
        180000);
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored);
    const std::string detail = "persisted1=" + std::to_string(recs[0].lastAccessBefore) +
                               " persisted2=" + std::to_string(recs[1].lastAccessBefore) +
                               " restoredAt1=" + std::to_string(recs[0].lastAccessAfter) +
                               " moved=" + std::to_string(moved) +
                               " mo=" + (mo.ok ? std::string("ok") : std::string("FAIL"));
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
}

// ---------------------------------------------------------------------------------------------
// R2b / R2b_Bound: the 24 h guard at admission (URL age seam).
// ---------------------------------------------------------------------------------------------

class UrlAgeSeam
{
public:
    UrlAgeSeam(const std::string& url, const ::mega::m_time_t addS)
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedUrlAgeS =
            [url, addS, hits = mHits](const std::string& u, ::mega::m_time_t& ageS)
        {
            if (u == url)
            {
                ageS += addS;
                hits->fetch_add(1);
            }
        };
    }

    ~UrlAgeSeam()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsPinnedUrlAgeS = nullptr;
    }

    UrlAgeSeam(const UrlAgeSeam&) = delete;
    UrlAgeSeam& operator=(const UrlAgeSeam&) = delete;

    unsigned hits() const
    {
        return mHits->load();
    }

private:
    std::shared_ptr<std::atomic<unsigned>> mHits = std::make_shared<std::atomic<unsigned>>(0);
};

constexpr ::mega::m_time_t kDayS = 24 * 3600;

void runR2b(::SdkTest& t)
{
    const std::string cell = "R2b";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    EngineEventCounter events;
    RestoreDriver d(t, cell, distinctFiles(2, 32 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, kCap4MiB));
    // File B's URL is older than 24 h: it must be invalidated at its admission, never connected.
    const StagedFile& b = d.files()[1];
    UrlAgeSeam ageSeam(b.url, kDayS + 60);
    HandshakeCounter handshakes;
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    std::map<int, Clock::time_point> restartAt;
    const auto t0 = Clock::now();
    while (msSince(t0) < 200000 && d.finishes().completed(d.names()) < 2)
    {
        const auto snaps = snapshotsByName(d.api(), 5);
        const auto it = snaps.find(b.name);
        if (it != snaps.end() && it->second.serializedWsSessionUrl != b.url &&
            !restartAt.count(b.tag))
        {
            restartAt[b.tag] = Clock::now();
        }
        Snapshot s;
        if (restartAt.count(b.tag) && fetchRestoreSnapshot(d.api(), s, 5) && s.found)
        {
            if (const auto* e = findFileByTag(s, b.tag);
                e && e->keySnapshotted && e->urlh != b.urlh)
            {
                ro.recordAfter(*e);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    Snapshot s;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s, 10) && s.found);
    if (const auto why = noAdmissionReason(s))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    const unsigned hsToAged = handshakes.count(b.url);
    const bool invalidated = restartAt.count(b.tag) > 0;
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo, restartAt);
    const bool red = hsToAged > 0 || !invalidated;
    const std::string detail =
        "handshakesToAged=" + std::to_string(hsToAged) +
        " invalidated=" + std::to_string(invalidated) +
        " invalidationEvents=" + std::to_string(events.invalidationsOf(b.urlh)) +
        " ageSeamHits=" + std::to_string(ageSeam.hits()) +
        " completed=" + std::to_string(d.finishes().completed(d.names())) +
        " ro=" + (mo.ok ? "ok" : "FAIL");
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "RO/MO: " << mo.str();
}

void runR2bBound(::SdkTest& t)
{
    const std::string cell = "R2b_Bound";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    EngineEventCounter events;
    RestoreDriver d(t, cell, {FileSpec{64 * kMiB, 0, false}});
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, 1024 * 1024));
    const StagedFile& a = d.files().front();
    // Just under 24 h: only a URL whose last use is not refreshed by its credits ages out.
    UrlAgeSeam ageSeam(a.url, kDayS - 30);
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    long long maxConfirmed = 0;
    bool restarted = false;
    bool urlChanged = false;
    bool paused = false;
    bool resumed = false;
    const auto t0 = Clock::now();
    while (msSince(t0) < 200000 && !d.finishes().finish(a.name))
    {
        const auto snaps = snapshotsByName(d.api(), 5);
        const auto it = snaps.find(a.name);
        if (it != snaps.end())
        {
            urlChanged = urlChanged || it->second.serializedWsSessionUrl != a.url;
            restarted = restarted ||
                        it->second.progressCompleted + static_cast<long long>(kMiB) < maxConfirmed;
            maxConfirmed = std::max<long long>(maxConfirmed, it->second.progressCompleted);
        }
        // A pause and a resume at 40 s: the bound file is admitted again past the 24 h mark.
        if (!paused && msSince(t0) > 40000)
        {
            paused = pauseByTag(d.api(), a.tag, true);
        }
        if (paused && !resumed && msSince(t0) > 45000)
        {
            resumed = pauseByTag(d.api(), a.tag, false);
        }
        if (resumed && msSince(t0) > 60000)
        {
            d.api().setMaxUploadSpeed(-1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    Snapshot s;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s, 10) && s.found);
    if (const auto why = noAdmissionReason(s))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo);
    const unsigned inval = events.invalidationsOf(a.urlh);
    const bool red = inval > 0 || urlChanged || restarted;
    const std::string detail =
        "invalidations=" + std::to_string(inval) + " urlChanged=" + std::to_string(urlChanged) +
        " restarted=" + std::to_string(restarted) +
        " pausedResumed=" + std::to_string(paused && resumed) +
        " ageSeamHits=" + std::to_string(ageSeam.hits()) + " ro=" + (mo.ok ? "ok" : "FAIL");
    EXPECT_TRUE(reportVerdict(cell, Expectation{'G', 'G', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "RO/MO: " << mo.str();
}

// Restored pinned pools of one E1 snapshot (R5m, RR-Mixed): pools with live work of a restored file
// (`tags`); `busy` = holding a thread beyond the parked one or a connection; a waiting pool must
// hold exactly one parked thread and no connection.
struct WaitingPoolCensus
{
    unsigned pinnedLive = 0;
    unsigned busy = 0;
    unsigned waiting = 0;
    unsigned waitingViolations = 0;
    unsigned parkedThreads = 0; // threads of the waiting pools
};

WaitingPoolCensus waitingPoolCensus(const Snapshot& s, const std::set<int>& tags)
{
    WaitingPoolCensus c;
    for (const auto& p: s.pools)
    {
        if (!p.pinned || p.retiring)
        {
            continue;
        }
        bool live = false;
        for (const auto& f: s.files)
        {
            live = live || (f.urlh == p.urlh && tags.count(f.tag) && f.confirmed < f.size);
        }
        if (!live)
        {
            continue;
        }
        ++c.pinnedLive;
        c.busy += (p.activeThreads > 1 || p.openConns > 0) ? 1 : 0;
        if (p.waiting)
        {
            ++c.waiting;
            c.parkedThreads += p.activeThreads;
            c.waitingViolations += (p.activeThreads != 1 || p.openConns != 0) ? 1 : 0;
        }
    }
    return c;
}

// ---------------------------------------------------------------------------------------------
// R5m: restored pools that are not admitted hold one parked thread and no connection, also after
// setMaxConnections(4/8) and an engine restart; fresh small files run beside them.
// ---------------------------------------------------------------------------------------------

void runR5m(::SdkTest& t)
{
    const std::string cell = "R5m";
    constexpr int kSmall = 60;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    RestoreDriver d(t, cell, distinctFiles(6, 32 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, 2 * 1024 * 1024));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));

    // Fresh small files beside the restored ones.
    std::vector<std::string> smallNames;
    std::vector<fs::path> smallPaths;
    auto removeSmall = ::mega::makeScopedDestructor(
        [&smallPaths]()
        {
            for (const auto& p: smallPaths)
            {
                std::error_code ignore;
                fs::remove(p, ignore);
            }
        });
    {
        std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        const std::string stamp = std::to_string(Clock::now().time_since_epoch().count());
        for (int i = 0; i < kSmall; ++i)
        {
            smallNames.push_back("r6775_R5m_small_" + stamp + "_" + std::to_string(i) + ".bin");
            smallPaths.push_back(fs::absolute(u8path_compat(smallNames.back())));
            sdk_test::createRandomFile(smallPaths.back(), 128 * 1024);
            d.api().startUpload(path_u8string(smallPaths.back()),
                                folderNode.get(),
                                nullptr,
                                &options,
                                nullptr);
        }
    }

    const auto tags = restoredTags(d.files());
    ClassCounter classes;
    std::ostringstream detail;
    bool red = false;
    bool noAdmissionChecked = false;
    // Worst of three samples, 1 s apart: restored pinned pools holding a thread beyond the parked
    // one or a connection (busy) vs the classes; E1-waiting pools must be fully parked.
    const auto checkpoint = [&](const std::string& label)
    {
        unsigned worstBusy = 0;
        unsigned waitingViolations = 0;
        unsigned pinnedPools = 0;
        for (int i = 0; i < 3; ++i)
        {
            Snapshot s;
            if (fetchRestoreSnapshot(d.api(), s, 10) && s.found)
            {
                if (!noAdmissionChecked)
                {
                    noAdmissionChecked = true;
                    if (const auto why = noAdmissionReason(s))
                    {
                        return std::optional<std::string>(*why);
                    }
                }
                classes.note(s, tags);
                const auto w = waitingPoolCensus(s, tags);
                waitingViolations += w.waitingViolations;
                worstBusy = std::max(worstBusy, w.busy);
                pinnedPools = std::max(pinnedPools, w.pinnedLive);
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        const unsigned n = classes.count(d.files());
        red = red || worstBusy > n || waitingViolations > 0;
        detail << " " << label << "{pinnedLive=" << pinnedPools << " busy=" << worstBusy
               << " waitingViolations=" << waitingViolations << "}";
        return std::optional<std::string>();
    };
    std::this_thread::sleep_for(std::chrono::seconds(5));
    if (const auto why = checkpoint("steady"))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *why);
    }
    ASSERT_TRUE(setMaxConnections(d.api(), 4));
    std::this_thread::sleep_for(std::chrono::seconds(3));
    (void)checkpoint("C4");
    ASSERT_TRUE(setMaxConnections(d.api(), 8));
    std::this_thread::sleep_for(std::chrono::seconds(3));
    (void)checkpoint("C8");
    const bool restartedOk = restartEngine(d.api(), 60);
    EXPECT_TRUE(restartedOk) << "restartEngineForTesting did not return";
    std::this_thread::sleep_for(std::chrono::seconds(5));
    (void)checkpoint("restart");
    const bool smallDone = ::SdkTest::WaitFor(
        [&d, &smallNames]()
        {
            return d.finishes().completed(smallNames) == smallNames.size();
        },
        180000);
    detail << " classes=" << classes.count(d.files())
           << " smallCompleted=" << d.finishes().completed(smallNames) << "/" << kSmall
           << " engineRestart=" << restartedOk;
    EXPECT_TRUE(smallDone) << "fresh small files did not complete beside the restored pools";
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', 'G', '-', 'G'}, red, detail.str()))
        << detail.str();
}

// ---------------------------------------------------------------------------------------------
// B1 (r67d): the admission pass of a restore runs at the engine kick
// ---------------------------------------------------------------------------------------------

// The engine kick that follows the enqueue of restored uploads (MegaClient::dispatchTransfers).
constexpr const char* kKickLine = "kick WS engine";

long long msFromTo(const Clock::time_point from, const Clock::time_point to)
{
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}

// The class bounds are known (E1) before a release, so an admission waits for its pass only.
bool waitClassBounds(::mega::MegaApi& api, const unsigned timeoutMs)
{
    return ::SdkTest::WaitFor(
        [&api]()
        {
            Snapshot s;
            return fetchRestoreSnapshot(api, s, 5) && s.found && !s.bounds.empty();
        },
        timeoutMs);
}

// I1w_FirstAdmitAfterKick: a restored upload is admitted at the engine kick that follows its
// enqueue, not at the manager's next poll (up to 0.5 s later). Four restored files of one class,
// the class bounds known before each release, six relaunch rounds. Per round: the first
// [WsAdmit] admit after the release minus the first kick after it (a manager pass between the
// enqueue and the kick admits before it, so |admit - kick| is judged). GREEN: <= 100 ms in at
// least 5 of 6 rounds (one slow round tolerated: load). Without the wake (a2-B1) the wait is the
// poll's phase, about uniform over 0-500 ms: 5 of 6 rounds by chance is about 1 %.
void runI1wFirstAdmitAfterKick(::SdkTest& t)
{
    const std::string cell = "I1w_FirstAdmitAfterKick";
    constexpr int kRounds = 6;
    constexpr int kFastRoundsMin = 5;
    constexpr long long kBoundMs = 100;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    echo.alsoRecord(kKickLine);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, distinctFiles(4, 64 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    std::ostringstream detail;
    int fast = 0;
    int measured = 0;
    for (int round = 1; round <= kRounds; ++round)
    {
        const std::string r = "round " + std::to_string(round) + ": ";
        ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
        ASSERT_NO_FATAL_FAILURE(d.apply(8, static_cast<long long>(kMiB)));
        if (!waitClassBounds(d.api(), 30000))
        {
            WS_RESTORE_FAIL_INVALID(InvalidCode::Staging,
                                    r + "no class bounds within 30 s of the relaunch");
        }
        const auto tRelease = d.release();
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(d.waitValid(60));
        (void)::SdkTest::WaitFor(
            [&echo, tRelease]()
            {
                return !echo.lines("[WsAdmit] admit ", tRelease).empty();
            },
            10000);
        const auto admits = echo.lines("[WsAdmit] admit ", tRelease);
        const auto kicks = echo.lines(kKickLine, tRelease);
        if (admits.empty())
        {
            if (armHasAdmission(declaredArm()))
            {
                WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission,
                                        r + "no admission within 10 s of the release");
            }
            detail << " r" << round << "=noAdmission";
            continue;
        }
        if (kicks.empty())
        {
            WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged,
                                    r + "no engine kick after the release");
        }
        const long long ms = msFromTo(kicks.front().when, admits.front().when);
        ++measured;
        fast += std::llabs(ms) <= kBoundMs ? 1 : 0;
        detail << " r" << round << "=" << ms
               << "ms(kickAfterRelease=" << msFromTo(tRelease, kicks.front().when) << "ms)";
    }
    // The files finish after the last round (cap lifted), so MO is judged.
    ASSERT_NO_FATAL_FAILURE(d.apply(8, -1));
    const auto names = d.names();
    const bool allDone = ::SdkTest::WaitFor(
        [&d, &names]()
        {
            return d.finishes().completed(names) == names.size();
        },
        300000);
    const MoResult mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo);
    const bool red = measured > 0 && fast < kFastRoundsMin;
    const std::string text = "kickToFirstAdmit:" + detail.str() + " fast=" + std::to_string(fast) +
                             "/" + std::to_string(measured) +
                             " boundMs=" + std::to_string(kBoundMs) +
                             " completed=" + std::to_string(d.finishes().completed(names)) + "/" +
                             std::to_string(names.size()) + " MO=" + mo.str();
    Expectation e{'-', 'G', 'G', 'G'};
    e.a2noB1 = 'R';
    EXPECT_TRUE(reportVerdict(cell, e, red, text)) << text;
    EXPECT_TRUE(allDone) << "the restored files did not finish within 300 s of the last round";
    EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
}

// I1w_Burst (local): B1's wake is once per dispatch pass, not once per restored file. N restored
// files of one class (R6775_BURST_N, default 200) are enqueued by one restore loop. The
// manager-poll seam counts the polls in the 2 s after the release: <= 2 s / 0.5 s + 4 = 8 (a wake
// per enqueue runs a manager pass per file); exactly one URL admitted in that time (one class, a
// file that cannot finish in 2 s); no handshake to a restored URL that was not admitted.
void runI1wBurst(::SdkTest& t)
{
    const std::string cell = "I1w_Burst";
    const int n = static_cast<int>(envInt("R6775_BURST_N", 200));
    constexpr long long kWindowMs = 2000;
    constexpr std::size_t kMaxPolls = 8;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, distinctFiles(n, 4 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, 256 * 1024));
    if (!waitClassBounds(d.api(), 30000))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::Staging,
                                "no class bounds within 30 s of the relaunch");
    }

    struct Polls
    {
        std::mutex mutex;
        std::vector<Clock::time_point> at;
    };

    auto polls = std::make_shared<Polls>();
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsManagerPoll = [polls]()
        {
            std::lock_guard<std::mutex> lk(polls->mutex);
            polls->at.push_back(Clock::now());
        };
    }
    auto clearHook = ::mega::makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsManagerPoll = nullptr;
        });
    const auto tRelease = d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(120));
    const auto windowEnd = tRelease + std::chrono::milliseconds(kWindowMs);
    std::this_thread::sleep_until(windowEnd + std::chrono::milliseconds(200));
    std::size_t pollsInWindow = 0;
    std::size_t shortPolls = 0; // a poll that started < 400 ms after the previous one
    {
        std::lock_guard<std::mutex> lk(polls->mutex);
        std::optional<Clock::time_point> prev;
        for (const auto& p: polls->at)
        {
            if (p >= tRelease && p <= windowEnd)
            {
                ++pollsInWindow;
                shortPolls += prev && msFromTo(*prev, p) < 400 ? 1u : 0u;
            }
            prev = p;
        }
    }
    std::set<std::string> admitted;
    for (const auto& l: echo.lines("[WsAdmit] admit ", tRelease))
    {
        if (l.when <= windowEnd)
        {
            admitted.insert(cb::lineField(l.text, "urlh"));
        }
    }
    std::set<std::string> restoredUrlhs;
    for (const auto& f: d.files())
    {
        restoredUrlhs.insert(f.urlh);
    }
    unsigned waitingHandshakes = 0;
    for (const auto& l: echo.lines("[CurlHttpIO::wsHandshake] BEGIN", tRelease))
    {
        const auto at = l.text.find("[urlh=");
        const std::string h = at == std::string::npos ? "" : l.text.substr(at + 6, 8);
        waitingHandshakes +=
            l.when <= windowEnd && restoredUrlhs.count(h) && !admitted.count(h) ? 1u : 0u;
    }
    const bool noAdmissionArm = !armHasAdmission(declaredArm());
    if (admitted.empty() && !noAdmissionArm)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission,
                                "no admission in the 2 s after the release");
    }
    const bool red = pollsInWindow > kMaxPolls || admitted.size() != 1 || waitingHandshakes > 0;
    const std::string text =
        "files=" + std::to_string(n) + " pollsIn2s=" + std::to_string(pollsInWindow) +
        " shortPolls=" + std::to_string(shortPolls) + " maxPolls=" + std::to_string(kMaxPolls) +
        " admittedUrls=" + std::to_string(admitted.size()) +
        " waitingHandshakes=" + std::to_string(waitingHandshakes);
    Expectation e{'-', 'G', 'G', 'G'};
    e.a2noB1 = 'G';
    EXPECT_TRUE(reportVerdict(cell, e, red, text)) << text;
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadRestoreTest, I1)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    FanoutCell c;
    c.cell = "I1";
    c.expect = {'R', 'G', '-', 'G'};
    c.files = distinctFiles(6, 64 * kMiB);
    c.shortGateMs = 10000;
    runFanoutCell(*this, c);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1_C3)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    FanoutCell c;
    c.cell = "I1_C3";
    c.expect = {'R', '-', '-', 'G'};
    c.files = distinctFiles(6, 64 * kMiB);
    c.conns = 3;
    c.shortGateMs = 10000;
    runFanoutCell(*this, c);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1s)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1s___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    FanoutCell c;
    c.cell = "I1s";
    c.expect = {'R', 'G', '-', 'G'};
    // Two files on one URL (one slot), then three on distinct URLs.
    c.files = {FileSpec{48 * kMiB, 0, false},
               FileSpec{48 * kMiB, 0, false},
               FileSpec{48 * kMiB, 1, false},
               FileSpec{48 * kMiB, 2, false},
               FileSpec{48 * kMiB, 3, false}};
    c.siblingGuard = true;
    c.mo = true;
    runFanoutCell(*this, c);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1p)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1p___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runI1p(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1r)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1r___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    FanoutCell c;
    c.cell = "I1r";
    c.expect = {'R', 'R', 'R', 'G'};
    c.files = distinctFiles(3, 32 * kMiB);
    c.fanoutCriterion = false;
    c.d6 = true;
    c.refreshEveryS = 10;
    c.refreshAfterCompletion = true;
    runFanoutCell(*this, c);
#endif
}

#ifndef NDEBUG
namespace
{
namespace cb = ::mega::test::wsupload::restore::cellsb;

// Force-closes the first connection of `url` that passes a send pass once armed
// (onWsConnForceCloseNow); records when.
class ScopedForceClose
{
public:
    ScopedForceClose():
        mState(std::make_shared<State>())
    {
        auto st = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsConnForceCloseNow =
            [st](::mega::ws::WsConn* conn, ::mega::ws::WsPool*, const std::string& url)
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            if (st->url.empty() || st->done || url != st->url)
            {
                return false;
            }
            st->done = true;
            st->conn = conn;
            st->at = std::chrono::steady_clock::now();
            return true;
        };
    }

    ~ScopedForceClose()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
    }

    ScopedForceClose(const ScopedForceClose&) = delete;
    ScopedForceClose& operator=(const ScopedForceClose&) = delete;

    void arm(const std::string& url)
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        mState->url = url;
    }

    // The closed connection and when, once done.
    std::optional<std::pair<const void*, std::chrono::steady_clock::time_point>> done() const
    {
        std::lock_guard<std::mutex> lk(mState->mutex);
        if (!mState->done)
        {
            return std::nullopt;
        }
        return std::make_pair(mState->conn, mState->at);
    }

private:
    struct State
    {
        mutable std::mutex mutex;
        std::string url;
        bool done = false;
        const void* conn = nullptr;
        std::chrono::steady_clock::time_point at{};
    };

    std::shared_ptr<State> mState;
};

// I1r_CloseInGrace: one restored file (C = 1) completes; <= 1 s after its completion frame (L8) the
// cell force-closes the pool's connection. The finished pinned pool must not reconnect: 0
// handshakes to its URL after L8, exactly one close of that connection after L8 (the forced one), 0
// OPEN connections on the pool <= 7 s after L8 (retirement), MO. RED (a2m, retirement removed): a
// handshake to the URL after L8 (HANDSHAKE_AFTER_L8). Validity (else NOT_ENGAGED): L8 seen for A
// and the forced close came <= 1.5 s after it.
bool runCloseInGraceCell(cb::StallScenario& sc, ScopedForceClose& forceClose)
{
    const cb::RoleFile a = sc.file("A");
    const auto t0 = std::chrono::steady_clock::now();
    std::optional<ScopedWsCellLogEcho::KeygenLine> l8;
    (void)sc.waitFor(
        [&]()
        {
            for (const auto& l: sc.echo().lines(cb::kL8Marker, sc.releasedAt()))
            {
                if (l.text.find("[urlh=" + a.urlh + "]") != std::string::npos)
                {
                    l8 = l;
                    return true;
                }
            }
            return false;
        },
        180000);
    if (l8)
    {
        forceClose.arm(a.url);
    }
    (void)sc.waitFor(
        [&forceClose]()
        {
            return forceClose.done().has_value();
        },
        3000);
    const auto forced = forceClose.done();
    if (!l8 || !forced || cb::msBetween(l8->when, forced->second) > 1500)
    {
        sc.cleanup();
        ADD_FAILURE() << invalidMessage(
            InvalidCode::NotEngaged,
            std::string("L8=") + (l8 ? "1" : "0") + " forcedCloseAfterL8Ms=" +
                (l8 && forced ? std::to_string(cb::msBetween(l8->when, forced->second)) : "-"));
        return false;
    }
    std::this_thread::sleep_until(l8->when + std::chrono::milliseconds(8000));
    const unsigned hsAfterL8 = sc.events().handshakesTo(a.url, l8->when);
    unsigned closesOfConn = 0;
    for (const auto& c: sc.events().closes())
    {
        closesOfConn += c.conn == forced->first && c.t >= l8->when ? 1u : 0u;
    }
    const auto reopens = sc.events().opensOf(a.urlh, forced->second);
    std::optional<long long> zeroOpenMs;
    for (const auto& smp: sc.e1().samples())
    {
        if (smp.t < l8->when)
        {
            continue;
        }
        const auto* p = cb::poolOfUrlh(smp.s, a.urlh, true);
        if (!p || p->openConns == 0)
        {
            zeroOpenMs = cb::msBetween(l8->when, smp.t);
            break;
        }
    }
    const bool done = sc.waitFor(
                          [&sc]()
                          {
                              return sc.finished("A");
                          },
                          30000) &&
                      sc.completed("A");
    const auto mo = sc.verify({}, /*requireAll=*/done);
    std::string detail =
        "forcedCloseAfterL8Ms=" + std::to_string(cb::msBetween(l8->when, forced->second)) +
        " handshakesAfterL8=" + std::to_string(hsAfterL8) +
        " closesOfConnAfterL8=" + std::to_string(closesOfConn) +
        " reopens=" + std::to_string(reopens.size()) +
        " zeroOpenAfterL8Ms=" + (zeroOpenMs ? std::to_string(*zeroOpenMs) : std::string("never")) +
        " completed=" + (done ? "1" : "0") + " MO=" + mo.str() +
        " wallMs=" + std::to_string(cb::msBetween(t0, std::chrono::steady_clock::now()));
    if (hsAfterL8 > 0)
    {
        return sc.report(cb::Outcome::Red, "signature=HANDSHAKE_AFTER_L8 " + detail);
    }
    const bool green =
        closesOfConn == 1 && reopens.empty() && zeroOpenMs && *zeroOpenMs <= 7000 && done && mo.ok;
    return sc.report(green ? cb::Outcome::Green : cb::Outcome::RedOther, detail);
}
} // namespace
#endif

TEST_F(SdkWsUploadRestoreTest, I1r_CloseInGrace)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1r_CloseInGrace___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    cb::ScopedAckStallWindow ackWindow;
    ScopedForceClose forceClose;
    cb::ScenarioSpec spec;
    spec.cell = "I1r_CloseInGrace";
    spec.conns = 1;
    cb::Role a;
    a.id = "A";
    a.sizeRole = cb::SizeRole::Big;
    a.want = 16 * kMiB;
    a.restored = true;
    spec.roles = {a};
    spec.expect = {'-', '-', 'R', 'G'};
    cb::StallScenario sc(*this, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());
    EXPECT_TRUE(runCloseInGraceCell(sc, forceClose));
#endif
}

TEST_F(SdkWsUploadRestoreTest, I6)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I6___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runI6(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I7)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I7___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runPausedRefreshCell(*this, "I7", PausedVariant::Fresh);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I7p)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I7p___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runPausedRefreshCell(*this, "I7p", PausedVariant::Pinned);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I7r)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I7r___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runPausedRefreshCell(*this, "I7r", PausedVariant::ParkedResend);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I7f)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I7f___";
    WS_RESTORE_REQUIRE_HOOKS();
    // Local-only (R6775_LOCAL=1): it counts every pool refresh in its 45 s window, and a server
    // distress event also refreshes pools, which fails it with no product fault.
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runI7f(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, R2a)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.R2a___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runR2a(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, R2b)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.R2b___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runR2b(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, R2b_Bound)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.R2b_Bound___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runR2bBound(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, R5m)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.R5m___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runR5m(*this);
#endif
}

// Census: 6 x 64 MiB restored at C=8 under a 4 MiB/s cap (>= 96 s of upload); admission bound (one
// class: <= 1 pinned pool sending, <= C OPEN connections on it) and retirement (each completed pool
// closes its connections <= 7 s after its completion; none idle 7 s after the last). Window 96 s +
// 7 s + slack.
TEST_F(SdkWsUploadRestoreTest, RestoredPinnedPoolsCensus)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.RestoredPinnedPoolsCensus___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    FanoutCell c;
    c.cell = "RestoredPinnedPoolsCensus";
    c.expect = {'R', 'R', 'R', 'G'};
    c.files = distinctFiles(6, 64 * kMiB);
    c.observeS = 170;
    c.fanoutCriterion = false;
    c.censusCriterion = true;
    c.d6 = true;
    runFanoutCell(*this, c);
#endif
}

// =============================================================================================
// Extended-local cells (R6775_EXTENDED=1)
// =============================================================================================

#ifndef NDEBUG
namespace
{

// Pools sending a file of class `cls` (heads of the class): class pools by their own class,
// pinned pools by the class of their bound file.
unsigned headsInClass(const Snapshot& s, const int cls)
{
    unsigned heads = 0;
    for (const auto& p: s.pools)
    {
        if (!p.hasUploadingFile || !p.openConns)
        {
            continue;
        }
        if (!p.pinned)
        {
            heads += p.cls == cls ? 1 : 0;
            continue;
        }
        for (const auto& f: s.files)
        {
            if (f.bound && f.urlh == p.urlh && f.cls == cls)
            {
                ++heads;
                break;
            }
        }
    }
    return heads;
}

// AFreshSameClass: 3 restored files of class X, then 1 fresh file of X: 2 heads in X <= 5 s
// after the fresh start, and both advance (neither starves).
void runAFreshSameClass(::SdkTest& t)
{
    const std::string cell = "AFreshSameClass";
    constexpr std::size_t kSize = 64 * kMiB;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    RestoreDriver d(t, cell, distinctFiles(3, kSize));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, 6LL * 1024 * 1024));
    ASSERT_TRUE(resetHighWaterMarks(d.api()));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    // A restored head first.
    int cls = -1;
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&]()
        {
            Snapshot s;
            if (!fetchRestoreSnapshot(d.api(), s, 5) || !s.found)
            {
                return false;
            }
            for (const auto& f: s.files)
            {
                if (f.bound && f.hinted && f.cls >= 0)
                {
                    cls = f.cls;
                    return true;
                }
            }
            return false;
        },
        30000))
        << "no restored file became a head";
    const std::string freshName =
        "r6775_AFresh_" + std::to_string(Clock::now().time_since_epoch().count()) + ".bin";
    const fs::path freshPath = fs::absolute(u8path_compat(freshName));
    sdk_test::createRandomFile(freshPath, kSize);
    auto removeFresh = ::mega::makeScopedDestructor(
        [&freshPath]()
        {
            std::error_code ignore;
            fs::remove(freshPath, ignore);
        });
    std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
    ASSERT_TRUE(folderNode);
    auto options = makeDefaultUploadOptions();
    d.api().startUpload(path_u8string(freshPath), folderNode.get(), nullptr, &options, nullptr);
    const auto tFresh = Clock::now();
    long long twoHeadsMs = -1;
    std::map<int, m_off_t> firstConfirmed;
    std::map<int, m_off_t> lastConfirmed;
    int freshTag = 0;
    while (msSince(tFresh) < 25000)
    {
        Snapshot s;
        if (fetchRestoreSnapshot(d.api(), s, 5) && s.found)
        {
            if (twoHeadsMs < 0 && headsInClass(s, cls) >= 2)
            {
                twoHeadsMs = msSince(tFresh);
            }
            for (const auto& f: s.files)
            {
                if (!f.hinted && f.size == static_cast<m_off_t>(kSize))
                {
                    freshTag = f.tag;
                }
                firstConfirmed.emplace(f.tag, f.confirmed);
                lastConfirmed[f.tag] = f.confirmed;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    Snapshot fin;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), fin, 10) && fin.found);
    bool restoredAdvanced = false;
    for (const auto& f: d.files())
    {
        restoredAdvanced = restoredAdvanced || lastConfirmed[f.tag] > firstConfirmed[f.tag];
    }
    const bool freshAdvanced = freshTag && lastConfirmed[freshTag] > firstConfirmed[freshTag];
    // No yield is registered here: a yield is reported as such, not as a third head.
    const auto yields = cb::yieldReleases(echo);
    const bool red = twoHeadsMs < 0 || twoHeadsMs > 5000 || !restoredAdvanced || !freshAdvanced ||
                     fin.hwm.hwmHeadsPerClass > cb::kHeadsPerClassMax || !yields.empty();
    const std::string detail = "class=" + std::to_string(cls) +
                               " twoHeadsMs=" + std::to_string(twoHeadsMs) +
                               " restoredAdvanced=" + std::to_string(restoredAdvanced) +
                               " freshAdvanced=" + std::to_string(freshAdvanced) + " " +
                               hwmString(fin.hwm) + " " + cb::yieldGateText(yields);
    EXPECT_TRUE(reportVerdict(cell, Expectation{'-', '-', '-', 'G'}, red, detail)) << detail;
}

// ABounds: the USC size-class bounds move (USC-B) and S2 refreshes: the admission re-keys in one
// pass (L1 rekey <= 1 per new class); MO.
void runABounds(::SdkTest& t)
{
    const std::string cell = "ABounds";
    constexpr std::size_t kSize = 32 * kMiB;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, distinctFiles(3, kSize));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, 2LL * 1024 * 1024));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    std::this_thread::sleep_for(std::chrono::seconds(5));
    Snapshot s0;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s0, 10) && s0.found);
    const int clsBefore = classOf(s0.bounds, static_cast<m_off_t>(kSize));
    // Move one bound so that the restored size lands in another class.
    auto moved = std::make_shared<std::atomic<int>>(0);
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUscSizeClasses =
            [moved](std::vector<std::pair<std::string, m_off_t>>& urls, bool&)
        {
            const auto size = static_cast<m_off_t>(kSize);
            std::size_t c = 0;
            while (c < urls.size() && urls[c].second && size >= urls[c].second)
            {
                ++c;
            }
            if (c < urls.size() && c > 0)
            {
                urls[c - 1].second = size + static_cast<m_off_t>(kMiB); // pulled into class c-1
            }
            else if (c == 0 && urls.size() > 1)
            {
                urls[0].second = size / 2; // pushed into class 1
            }
            moved->fetch_add(1);
        };
    }
    auto clearHook = ::mega::makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsUscSizeClasses = nullptr;
        });
    const auto tMove = Clock::now();
    ASSERT_TRUE(forceRefreshPools(d.api(), 10)) << "the forced refresh was not launched";
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&moved]()
        {
            return moved->load() > 0;
        },
        30000))
        << invalidMessage(InvalidCode::NotEngaged, "no USC reply reached the bounds seam");
    std::this_thread::sleep_for(std::chrono::seconds(5));
    Snapshot s1;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s1, 10) && s1.found);
    const int clsAfter = classOf(s1.bounds, static_cast<m_off_t>(kSize));
    if (clsBefore == clsAfter)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged,
                                "the bound move left the restored size in class " +
                                    std::to_string(clsBefore));
    }
    // L1 (LOG_FORMATS): one bounds line "rekey urlh=- ... reason=bounds" per applied change, then
    // (variant 1) one "rekey urlh=<h> ..." per slot whose class changed, in the same pass. The
    // restored files are one class: at most one admitted slot moves.
    const auto rekeys = echo.lines("[WsAdmit] rekey ", tMove);
    std::size_t boundsLines = 0;
    std::size_t slotLines = 0;
    for (const auto& l: rekeys)
    {
        (l.text.find(" urlh=- ") != std::string::npos ? boundsLines : slotLines) += 1;
    }
    long long spreadMs = 0;
    if (rekeys.size() > 1)
    {
        spreadMs = std::chrono::duration_cast<std::chrono::milliseconds>(rekeys.back().when -
                                                                         rekeys.front().when)
                       .count();
    }
    d.api().setMaxUploadSpeed(-1);
    (void)::SdkTest::WaitFor(
        [&d]()
        {
            return d.finishes().completed(d.names()) == d.names().size();
        },
        180000);
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo);
    const bool red =
        (armHasAdmission(declaredArm()) && boundsLines != 1) || slotLines > 1 || spreadMs > 1000;
    const std::string detail =
        "clsBefore=" + std::to_string(clsBefore) + " clsAfter=" + std::to_string(clsAfter) +
        " boundsRekeyLines=" + std::to_string(boundsLines) +
        " slotRekeyLines=" + std::to_string(slotLines) + " spreadMs=" + std::to_string(spreadMs) +
        " mo=" + (mo.ok ? std::string("ok") : std::string("FAIL"));
    EXPECT_TRUE(reportVerdict(cell, Expectation{'-', '-', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
}

// ANoUsc: the first USC reply after the relaunch is dropped: no admission before the second
// reply (~30 s later), an admission <= 5 s after it.
void runANoUsc(::SdkTest& t)
{
    const std::string cell = "ANoUsc";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    RestoreDriver d(t, cell, distinctFiles(2, 32 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());

    struct UscState
    {
        std::mutex mutex;
        std::vector<Clock::time_point> replies;
    };

    auto usc = std::make_shared<UscState>();
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsUscSizeClasses =
            [usc](std::vector<std::pair<std::string, m_off_t>>&, bool& drop)
        {
            std::lock_guard<std::mutex> lk(usc->mutex);
            usc->replies.push_back(Clock::now());
            drop = usc->replies.size() == 1;
        };
    }
    auto clearHook = ::mega::makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsUscSizeClasses = nullptr;
        });
    {
        // Count only the replies of the restored session.
        std::lock_guard<std::mutex> lk(usc->mutex);
        usc->replies.clear();
    }
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, kCap4MiB));
    const auto tRelease = d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    (void)::SdkTest::WaitFor(
        [&usc]()
        {
            std::lock_guard<std::mutex> lk(usc->mutex);
            return usc->replies.size() >= 2;
        },
        90000);
    std::this_thread::sleep_for(std::chrono::seconds(6));
    std::vector<Clock::time_point> replies;
    {
        std::lock_guard<std::mutex> lk(usc->mutex);
        replies = usc->replies;
    }
    const auto admits = echo.lines("[WsAdmit] admit", tRelease);
    long long beforeSecond = 0;
    long long firstAfterMs = -1;
    long long secondMs = -1;
    if (replies.size() >= 2)
    {
        secondMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(replies[1] - replies[0]).count();
        for (const auto& a: admits)
        {
            if (a.when < replies[1])
            {
                ++beforeSecond;
            }
            else if (firstAfterMs < 0)
            {
                firstAfterMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(a.when - replies[1])
                        .count();
            }
        }
    }
    if (replies.empty())
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged,
                                "no USC reply reached the seam in the restored session");
    }
    // No second reply within 90 s is RED (no pre-admission retry), not INVALID.
    const bool red =
        replies.size() < 2 || beforeSecond > 0 || firstAfterMs < 0 || firstAfterMs > 5000;
    const std::string detail = "uscReplies=" + std::to_string(replies.size()) +
                               " secondAfterFirstMs=" + std::to_string(secondMs) +
                               " admitsBeforeSecond=" + std::to_string(beforeSecond) +
                               " firstAdmitAfterSecondMs=" + std::to_string(firstAfterMs);
    EXPECT_TRUE(reportVerdict(cell, Expectation{'-', '-', '-', 'G'}, red, detail)) << detail;
}

// NetSwitch_Disconnect_C3 (mobile): network-switch disconnects (retryPendingConnections(true) ->
// wsNotifyNetworkDisconnect) during a restore at C=3: every file completes; MO; RO on a restart.
void runNetSwitchDisconnectC3(::SdkTest& t)
{
    const std::string cell = "NetSwitch_Disconnect_C3";
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, distinctFiles(3, 32 * kMiB));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(3, kCap4MiB));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    std::map<int, Clock::time_point> restartAt;
    std::map<int, long long> maxConfirmed;
    unsigned switches = 0;
    const auto t0 = Clock::now();
    while (msSince(t0) < 170000 && d.finishes().completed(d.names()) < d.names().size())
    {
        if ((switches == 0 && msSince(t0) > 5000) || (switches == 1 && msSince(t0) > 15000))
        {
            d.api().retryPendingConnections(true);
            ++switches;
        }
        const auto snaps = snapshotsByName(d.api(), 5);
        Snapshot s;
        const bool haveE1 = fetchRestoreSnapshot(d.api(), s, 5) && s.found;
        for (const auto& f: d.files())
        {
            const auto it = snaps.find(f.name);
            if (it == snaps.end())
            {
                continue;
            }
            const long long c = it->second.progressCompleted;
            if ((c + static_cast<long long>(kMiB) < maxConfirmed[f.tag] ||
                 it->second.serializedWsSessionUrl != f.url) &&
                !restartAt.count(f.tag))
            {
                restartAt[f.tag] = Clock::now();
            }
            maxConfirmed[f.tag] = std::max(maxConfirmed[f.tag], c);
            if (haveE1 && restartAt.count(f.tag))
            {
                if (const auto* e = findFileByTag(s, f.tag); e && e->keySnapshotted)
                {
                    ro.recordAfter(*e);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo, restartAt);
    const bool red = d.finishes().completed(d.names()) < d.names().size() || !mo.ok;
    const std::string detail = "switches=" + std::to_string(switches) +
                               " restarts=" + std::to_string(restartAt.size()) +
                               " completed=" + std::to_string(d.finishes().completed(d.names())) +
                               " mo=" + (mo.ok ? std::string("ok") : std::string("FAIL"));
    EXPECT_TRUE(reportVerdict(cell, Expectation{'G', '-', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "MO/RO: " << mo.str();
}

// I1_Fold: one 160 MiB upload quit past the MAC fold (> 97.5 MiB contiguous) plus one small
// upload; the restore keeps the large upload's progress (no restart from 0) and both complete
// with the same key (RO 1-6), the strict meta-MAC and a download.
struct MacMapProbe
{
    long long progress = -1;
    std::size_t macEntries = 0;
};

bool probeMacMap(::mega::MegaApi& api, const int tag, MacMapProbe& out)
{
    return runOnClientThreadWithResult<MacMapProbe>(
        api,
        out,
        10,
        [tag](::mega::MegaClient* client, std::shared_ptr<std::promise<MacMapProbe>> promise)
        {
            MacMapProbe p;
            if (client)
            {
                for (const auto& entry: client->multi_transfers[::mega::PUT])
                {
                    const ::mega::Transfer* tr = entry.second;
                    if (tr && tr->tag == tag)
                    {
                        p.progress = static_cast<long long>(tr->progresscompleted);
                        p.macEntries = tr->chunkmacs.size();
                    }
                }
            }
            promise->set_value(p);
        });
}

void runI1Fold(::SdkTest& t)
{
    const std::string cell = "I1_Fold";
    constexpr std::size_t kLarge = 160 * kMiB;
    constexpr long long kQuitAt = 110LL * 1024 * 1024; // past the fold (~97.5 MiB contiguous)
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    // The small file first (paused once it has a URL), then the large one on another URL.
    RestoreDriver d(t, cell, {FileSpec{8 * kMiB, 0, true}, FileSpec{kLarge, 1, false}});
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.pauseFlagged());
    ASSERT_NO_FATAL_FAILURE(d.fill(kQuitAt, 8000000, {1}));
    std::this_thread::sleep_for(std::chrono::seconds(3)); // the acks merge and the fold runs
    MacMapProbe before;
    ASSERT_TRUE(probeMacMap(d.api(), d.files()[1].tag1, before));
    const bool foldEngaged =
        before.progress >= kQuitAt &&
        before.macEntries <
            static_cast<std::size_t>(before.progress / static_cast<long long>(kMiB));
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, -1));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    ASSERT_TRUE(pauseByTag(d.api(), d.files()[0].tag, false));
    const StagedFile& large = d.files()[1];
    long long minAfter = -1;
    const auto t0 = Clock::now();
    while (msSince(t0) < 540000 && d.finishes().completed(d.names()) < d.names().size())
    {
        const auto snaps = snapshotsByName(d.api(), 5);
        const auto it = snaps.find(large.name);
        if (it != snaps.end())
        {
            const long long c = it->second.progressCompleted;
            minAfter = minAfter < 0 ? c : std::min(minAfter, c);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    const auto mo = verifyRestoredFiles(d.api(), ro, d, &restored, &echo);
    const bool keptProgress = minAfter < 0 || minAfter >= large.progressAtQuit;
    const bool red = !keptProgress || !mo.ok || !foldEngaged;
    const std::string detail = "progressAtQuit=" + std::to_string(large.progressAtQuit) +
                               " minAfterRestore=" + std::to_string(minAfter) +
                               " macEntriesAtQuit=" + std::to_string(before.macEntries) +
                               " foldEngaged=" + std::to_string(foldEngaged) +
                               " completed=" + std::to_string(d.finishes().completed(d.names())) +
                               " mo=" + (mo.ok ? std::string("ok") : std::string("FAIL"));
    if (!foldEngaged)
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged, "the MAC fold did not engage: " + detail);
    }
    EXPECT_TRUE(reportVerdict(cell, Expectation{'G', '-', '-', 'G'}, red, detail)) << detail;
    EXPECT_TRUE(mo.ok) << "MO/RO: " << mo.str();
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadRestoreTest, AFreshSameClass)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.AFreshSameClass___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runAFreshSameClass(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, ABounds)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.ABounds___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runABounds(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, ANoUsc)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.ANoUsc___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runANoUsc(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1w_FirstAdmitAfterKick)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1w_FirstAdmitAfterKick___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    runI1wFirstAdmitAfterKick(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1w_Burst)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1w_Burst___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runI1wBurst(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, NetSwitch_Disconnect_C3)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.NetSwitch_Disconnect_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runNetSwitchDisconnectC3(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I1_Fold)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I1_Fold___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runI1Fold(*this);
#endif
}

// =============================================================================================
// Local cells (R6775_LOCAL=1): growth drivers (shaping is applied outside the process) and the
// cross-build restore. Parameters come from the environment:
//   R6775_PHASE = both (default) | stage | restore   split mode: one phase per process, state in
//   R6775_DIR (absolute; the cache folder is R6775_DIR/sdk_test_mega_cache_0, the account is env
//   index R6775_ACCOUNT, default 2), so process 2's RSS is the restore's only.
//   R6775_TWIN = restore (default) | fresh; R6775_N, R6775_C, R6775_S_MIB, R6775_PRE_MIB,
//   R6775_W_S. R6775_OUT_JSON: the summary line is also written there. The RR bench row and the
//   comparable axes come from benchmark/headers/RestartResumeBench.h (shared with the HTTP arm,
//   benchmark/SdkRrLegacy_test.cpp).
// =============================================================================================

#ifndef NDEBUG
namespace
{

using ::mega::test::rrbench::ComparableAxesSampler;
using ::mega::test::rrbench::kendallTau;
using ::mega::test::rrbench::ProcMem;
using ::mega::test::rrbench::readProcMem;
using ::mega::test::rrbench::resetPeakRss;
using ::mega::test::rrbench::RrRow;
using ::mega::test::rrbench::SplitSession;
using ::mega::test::rrbench::writeRow;

void writeSummary(const std::string& line)
{
    printLine(line);
    const std::string out = envStr("R6775_OUT_JSON");
    if (!out.empty())
    {
        std::ofstream(out, std::ios::app) << line << "\n";
    }
}

enum class GKind
{
    Restore, // G-restore (G4)
    Mixed, // G-mixed: 4 restored per class, 3 classes
    Mixclass, // B-mixclass: 6 restored + 6 fresh in one class
    RrMixed, // RR-Mixed: restored files waiting beside many small fresh files (R5)
};

const char* gCellName(const GKind k)
{
    switch (k)
    {
        case GKind::Restore:
            return "G_Restore";
        case GKind::Mixed:
            return "G_Mixed";
        case GKind::Mixclass:
            return "B_Mixclass";
        case GKind::RrMixed:
            return "RR_Mixed";
    }
    return "G";
}

// The RR bench cell of a run (R6775_RR_CELL overrides it: GRestore, G8, RFast, RSlow, ...).
std::string rrCellName(const GKind k)
{
    const std::string fromEnv = envStr("R6775_RR_CELL");
    if (!fromEnv.empty())
    {
        return fromEnv;
    }
    switch (k)
    {
        case GKind::Restore:
            return "GRestore";
        case GKind::Mixed:
            return "GMixed";
        case GKind::Mixclass:
            return "BMixclass";
        case GKind::RrMixed:
            return "Mixed";
    }
    return "G";
}

// Sizes per file: one class for Restore/Mixclass; Mixed spreads N files over the first
// R6775_MIXED_CLASSES (default 3) size classes, n / classes each. A class whose files would exceed
// R6775_MAX_FILE_MIB (default 1024) makes the run INVALID_STAGING (the live USC bounds decide it:
// a third class can start at several GiB).
std::optional<std::vector<std::size_t>> gSizes(const GKind k,
                                               const std::vector<m_off_t>& bounds,
                                               const int n,
                                               const std::size_t s,
                                               const std::size_t pre)
{
    std::vector<std::size_t> out;
    if (k != GKind::Mixed)
    {
        out.assign(static_cast<std::size_t>(n), s);
        return out;
    }
    const auto classes = static_cast<std::size_t>(envInt("R6775_MIXED_CLASSES", 3));
    const auto maxSize = static_cast<std::size_t>(envInt("R6775_MAX_FILE_MIB", 1024)) * kMiB;
    if (classes == 0 || bounds.size() < classes)
    {
        return std::nullopt;
    }
    for (std::size_t cls = 0; cls < classes; ++cls)
    {
        const auto lo = static_cast<std::size_t>(cls ? bounds[cls - 1] : 0);
        const auto hiBound = static_cast<std::size_t>(bounds[cls]);
        const std::size_t hi = hiBound ? hiBound : lo + 64 * kMiB;
        std::size_t size = std::min(lo + (hi - lo) / 2, lo + 48 * kMiB);
        size = std::max(size, pre + 2 * kMiB);
        if (size >= hi || size < lo || size > maxSize)
        {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(n) / classes; ++i)
        {
            out.push_back(size);
        }
    }
    return out;
}

// RR-Mixed: the R5 checkpoints (steady, then after setMaxConnections(4) and (8)), worst over each
// checkpoint's three E1 samples 1 s apart.
struct R5Result
{
    unsigned classes = 1; // size classes of the restored files
    unsigned pinnedLiveMax = 0;
    unsigned busyMax = 0;
    unsigned waitingMax = 0;
    unsigned waitingViolations = 0;
    unsigned parkedThreadsMax = 0;
    std::string detail;

    bool red() const
    {
        return busyMax > classes || waitingViolations > 0;
    }
};

void runGCell(::SdkTest& t, const GKind kind)
{
    const std::string cell = gCellName(kind);
    const std::string phase = envStr("R6775_PHASE", "both");
    const std::string twin = envStr("R6775_TWIN", "restore");
    const bool rrMixed = kind == GKind::RrMixed;
    const int defaultN = kind == GKind::Restore ? 25 : kind == GKind::Mixed ? 12 : rrMixed ? 20 : 6;
    const int n = static_cast<int>(envInt("R6775_N", defaultN));
    const int c = static_cast<int>(envInt("R6775_C", 8));
    const auto s = static_cast<std::size_t>(envInt("R6775_S_MIB", 24)) * kMiB;
    const auto pre = static_cast<std::size_t>(envInt("R6775_PRE_MIB", 5)) * kMiB;
    const int w = static_cast<int>(envInt("R6775_W_S", rrMixed ? 1200 : 480));
    const auto smallN = static_cast<std::size_t>(rrMixed ? envInt("R6775_SMALL_N", 1000) : 0);
    const auto smallSize = static_cast<std::size_t>(envInt("R6775_SMALL_KIB", 128)) * 1024;
    const bool split = phase == "stage" || phase == "restore";
    ASSERT_TRUE(phase == "both" || split) << "R6775_PHASE must be both|stage|restore";
    ASSERT_TRUE(twin == "restore" || twin == "fresh") << "R6775_TWIN must be restore|fresh";
    ASSERT_FALSE(split && twin == "fresh") << "the fresh twin runs in one process";
    printLine("[R6775_GCELL_PARAMS] cell=" + cell + " phase=" + phase + " twin=" + twin +
              " N=" + std::to_string(n) + " C=" + std::to_string(c) + " S=" + std::to_string(s) +
              " PRE=" + std::to_string(pre) + " W=" + std::to_string(w) +
              " smallN=" + std::to_string(smallN) + " smallSize=" + std::to_string(smallSize) +
              " arm=" + armName(declaredArm()));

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

    // Sizes (Mixed reads the size classes first).
    std::vector<std::size_t> sizes;
    if (phase != "restore")
    {
        Snapshot b;
        (void)::SdkTest::WaitFor(
            [&t, &b]()
            {
                return fetchRestoreSnapshot(*t.megaApi[0], b, 5) && b.found && !b.bounds.empty();
            },
            60000);
        const auto got = gSizes(kind, b.bounds, n, s, pre);
        if (!got)
        {
            std::string bs;
            for (const auto x: b.bounds)
            {
                bs += std::to_string(x) + ",";
            }
            WS_RESTORE_FAIL_INVALID(InvalidCode::Staging,
                                    "the size classes do not fit the cell: bounds=" + bs);
        }
        sizes = *got;
    }
    std::vector<FileSpec> specs;
    for (std::size_t i = 0; i < sizes.size(); ++i)
    {
        specs.push_back(FileSpec{sizes[i], static_cast<int>(i), false});
    }
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    EngineEventCounter events;
    CompletionFrameClock frames;
    RestoreDriver d(t, cell, specs);

    if (phase == "stage")
    {
        const fs::path files = sp->dir() / "files";
        std::error_code ec;
        fs::create_directories(files, ec);
        ASSERT_NO_FATAL_FAILURE(d.prepare(files));
        ASSERT_NO_FATAL_FAILURE(d.stage());
        if (pre > 0)
        {
            ASSERT_NO_FATAL_FAILURE(d.fillToQuitPoint(static_cast<m_off_t>(pre), 4000000));
        }
        ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
        ASSERT_NO_FATAL_FAILURE(d.writeStageState(sp->dir()));
        ASSERT_NO_FATAL_FAILURE(d.checkQuitPoints(static_cast<m_off_t>(pre)));
        d.hardQuit();
        sp->keep();
        printLine("[R6775_GCELL] cell=" + cell + " phase=stage staged=" + std::to_string(n));
        return;
    }

    // RR-Mixed: the small fresh files are written before the release (no local file I/O inside
    // the measured window) and start once the restore is valid.
    std::vector<std::string> smallNames;
    std::vector<fs::path> smallPaths;
    const fs::path smallDir = fs::absolute(
        u8path_compat("r6775_small_" + std::to_string(Clock::now().time_since_epoch().count())));
    auto removeSmall = ::mega::makeScopedDestructor(
        [&smallDir, rrMixed]()
        {
            if (rrMixed)
            {
                std::error_code ignored;
                fs::remove_all(smallDir, ignored);
            }
        });
    if (rrMixed)
    {
        std::error_code ec;
        fs::create_directories(smallDir, ec);
        for (std::size_t i = 0; i < smallN; ++i)
        {
            smallNames.push_back(smallDir.filename().string() + "_" + std::to_string(i) + ".bin");
            smallPaths.push_back(smallDir / smallNames.back());
            sdk_test::createRandomFile(smallPaths.back(), smallSize);
        }
    }
    const auto startSmall = [&d, &smallPaths]()
    {
        if (smallPaths.empty())
        {
            return;
        }
        std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        for (const auto& p: smallPaths)
        {
            d.api().startUpload(path_u8string(p), folderNode.get(), nullptr, &options, nullptr);
        }
    };

    std::vector<std::string> freshNames;
    Clock::time_point tStart;
    ProcMem atRelease;
    // Sampled from the release on: an unshaped restore can complete before the first sample.
    D6Tracker d6(frames);
    std::set<int> classSet; // size classes of the run's files (E1), over the whole run
    std::unique_ptr<WsgCensus> census;
    std::unique_ptr<ComparableAxesSampler> axes;
    if (twin == "restore")
    {
        if (phase == "restore")
        {
            std::string session;
            ASSERT_TRUE(d.readStageState(sp->dir(), session)) << "no staged state in R6775_DIR";
            ASSERT_NO_FATAL_FAILURE(d.relaunch(session.c_str(), splitRelaunch()));
            d.adoptFolder();
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(d.prepare());
            ASSERT_NO_FATAL_FAILURE(d.stage());
            if (pre > 0)
            {
                ASSERT_NO_FATAL_FAILURE(d.fillToQuitPoint(static_cast<m_off_t>(pre), 4000000));
            }
            ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
            ASSERT_NO_FATAL_FAILURE(d.checkQuitPoints(static_cast<m_off_t>(pre)));
            ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
        }
        ASSERT_NO_FATAL_FAILURE(d.apply(c, -1));
        ASSERT_TRUE(resetHighWaterMarks(d.api()));
        if (!split)
        {
            resetPeakRss();
        }
        atRelease = readProcMem();
        census = std::make_unique<WsgCensus>(d.api(), cell);
        census->start();
        axes = std::make_unique<ComparableAxesSampler>(d.api(), cell);
        axes->start();
        tStart = d.release();
        if (Snapshot first; fetchRestoreSnapshot(d.api(), first, 5) && first.found)
        {
            d6.note(first);
            for (const auto& ef: first.files)
            {
                if (ef.cls >= 0)
                {
                    classSet.insert(ef.cls);
                }
            }
        }
        ASSERT_FALSE(::testing::Test::HasFailure());
        ASSERT_TRUE(d.waitValid(60));
        ASSERT_NO_FATAL_FAILURE(startSmall());
    }
    else
    {
        ASSERT_NO_FATAL_FAILURE(d.prepare());
        ASSERT_TRUE(setMaxConnections(d.api(), c));
        d.api().setMaxUploadSpeed(-1);
        ASSERT_TRUE(resetHighWaterMarks(d.api()));
        resetPeakRss();
        atRelease = readProcMem();
        std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        census = std::make_unique<WsgCensus>(d.api(), cell);
        census->start();
        axes = std::make_unique<ComparableAxesSampler>(d.api(), cell);
        axes->start();
        tStart = Clock::now();
        for (const auto& f: d.files())
        {
            d.api().startUpload(path_u8string(f.path),
                                folderNode.get(),
                                nullptr,
                                &options,
                                nullptr);
        }
        ASSERT_NO_FATAL_FAILURE(startSmall());
    }

    // B-mixclass: six fresh files of the same class start with the restore.
    if (kind == GKind::Mixclass && twin == "restore")
    {
        std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        for (int i = 0; i < n; ++i)
        {
            freshNames.push_back("r6775_mixfresh_" +
                                 std::to_string(Clock::now().time_since_epoch().count()) + "_" +
                                 std::to_string(i) + ".bin");
            const fs::path p = fs::absolute(u8path_compat(freshNames.back()));
            sdk_test::createRandomFile(p, sizes.empty() ? d.files().front().spec.size : sizes[0]);
            d.api().startUpload(path_u8string(p), folderNode.get(), nullptr, &options, nullptr);
        }
    }

    // RR-Mixed (R5): per waiting restored pool 1 parked thread and 0 connections, at steady state
    // and after setMaxConnections(4) and (8); restored pools busy beyond the classes = no waiting
    // state.
    R5Result r5;
    if (rrMixed && twin == "restore")
    {
        const auto tags = restoredTags(d.files());
        ClassCounter restoredClasses;
        bool admissionChecked = false;
        std::optional<std::string> noAdmission;
        const auto checkpoint = [&](const std::string& label)
        {
            WaitingPoolCensus worst;
            unsigned violations = 0;
            for (int i = 0; i < 3; ++i)
            {
                Snapshot sn;
                if (fetchRestoreSnapshot(d.api(), sn, 10) && sn.found)
                {
                    if (!admissionChecked)
                    {
                        admissionChecked = true;
                        noAdmission = noAdmissionReason(sn);
                    }
                    d6.note(sn);
                    for (const auto& ef: sn.files)
                    {
                        if (ef.cls >= 0)
                        {
                            classSet.insert(ef.cls);
                        }
                    }
                    restoredClasses.note(sn, tags);
                    const auto wc = waitingPoolCensus(sn, tags);
                    violations += wc.waitingViolations;
                    worst.pinnedLive = std::max(worst.pinnedLive, wc.pinnedLive);
                    worst.busy = std::max(worst.busy, wc.busy);
                    worst.waiting = std::max(worst.waiting, wc.waiting);
                    worst.parkedThreads = std::max(worst.parkedThreads, wc.parkedThreads);
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            r5.pinnedLiveMax = std::max(r5.pinnedLiveMax, worst.pinnedLive);
            r5.busyMax = std::max(r5.busyMax, worst.busy);
            r5.waitingMax = std::max(r5.waitingMax, worst.waiting);
            r5.parkedThreadsMax = std::max(r5.parkedThreadsMax, worst.parkedThreads);
            r5.waitingViolations += violations;
            r5.detail += " " + label + "{pinnedLive=" + std::to_string(worst.pinnedLive) +
                         " busy=" + std::to_string(worst.busy) +
                         " waiting=" + std::to_string(worst.waiting) +
                         " parked=" + std::to_string(worst.parkedThreads) +
                         " waitingViolations=" + std::to_string(violations) + "}";
        };
        std::this_thread::sleep_for(std::chrono::seconds(5));
        checkpoint("steady");
        if (noAdmission)
        {
            WS_RESTORE_FAIL_INVALID(InvalidCode::NoAdmission, *noAdmission);
        }
        ASSERT_TRUE(setMaxConnections(d.api(), 4));
        std::this_thread::sleep_for(std::chrono::seconds(3));
        checkpoint("C4");
        ASSERT_TRUE(setMaxConnections(d.api(), 8));
        std::this_thread::sleep_for(std::chrono::seconds(3));
        checkpoint("C8");
        if (c != 8)
        {
            ASSERT_TRUE(setMaxConnections(d.api(), c));
        }
        r5.classes = restoredClasses.count(d.files());
    }

    const auto names = d.names();
    const auto allDone = [&d, &names, &smallNames]()
    {
        return d.finishes().completed(names) == names.size() &&
               d.finishes().completed(smallNames) == smallNames.size();
    };
    while (msSince(tStart) < w * 1000LL && !allDone())
    {
        Snapshot sn;
        if (fetchRestoreSnapshot(d.api(), sn, 5) && sn.found)
        {
            d6.note(sn);
            for (const auto& ef: sn.files)
            {
                if (ef.cls >= 0)
                {
                    classSet.insert(ef.cls); // every file of the run is the cell's
                }
                if (twin == "fresh" && ef.keySnapshotted)
                {
                    ro.recordBefore(ef); // the fresh twin's key at its pick
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (twin == "fresh")
    {
        for (auto& f: d.files())
        {
            if (const auto fin = d.finishes().finish(f.name))
            {
                f.tag = fin->tag;
            }
        }
    }
    const auto tAllDone = Clock::now();
    axes->stop(); // the comparable axes cover the measured window, as on the HTTP arm
    // Retirement settles after the last completion (bounded by the backstop).
    while (!d6.settled() && msSince(tAllDone) < D6Tracker::kBackstopMs)
    {
        Snapshot sn;
        if (fetchRestoreSnapshot(d.api(), sn, 5) && sn.found)
        {
            d6.note(sn);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    census->stop();
    const ProcMem atEnd = readProcMem();
    Snapshot fin;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), fin, 10) && fin.found);
    ::mega::ws::UploadEngine::WsUploadStatsForTesting stats;
    const bool statsOk =
        ::mega::test::wsupload::fetchWsUploadStatsForTesting(d.api(), stats, 30) && stats.found;

    std::vector<std::pair<std::size_t, Clock::time_point>> done;
    long long bytes = 0;
    for (std::size_t i = 0; i < d.files().size(); ++i)
    {
        if (const auto f = d.finishes().finish(d.files()[i].name); f && f->error == ::mega::API_OK)
        {
            done.emplace_back(i, f->when);
            bytes += static_cast<long long>(d.files()[i].spec.size) -
                     std::max<long long>(0, d.files()[i].progressAtQuit);
        }
    }
    // RR-Mixed: the small files count in the throughput (the whole mixed workload).
    const std::size_t smallDone = d.finishes().completed(smallNames);
    bytes += static_cast<long long>(smallDone * smallSize);
    const auto first = d.finishes().firstCompletion(names);
    const long long ttfcMs =
        first ? std::chrono::duration_cast<std::chrono::milliseconds>(*first - tStart).count() : -1;
    const long long wallMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(tAllDone - tStart).count();
    const double tau = kendallTau(done);
    const auto sum = census->summary();
    std::vector<long long> gaps = sum.handoffGapsMs;
    std::sort(gaps.begin(), gaps.end());
    const long long gapMedian = gaps.empty() ? -1 : gaps[gaps.size() / 2];
    std::string d6Detail;
    const bool d6Red = twin == "restore" && d6.red(d6Detail);
    MoResult mo =
        verifyRestoredFiles(d.api(), ro, d, twin == "restore" ? &restored : nullptr, &echo);
    for (std::size_t i = 0; i < smallNames.size(); ++i)
    {
        const auto f = d.finishes().finish(smallNames[i]);
        std::unique_ptr<::mega::MegaNode> node{
            f && f->error == ::mega::API_OK ? d.api().getNodeByHandle(f->node) : nullptr};
        const auto v = node ? ro.integrity().verify(d.api(), node.get(), smallPaths[i]) :
                              ro.integrity().recordMissing(smallPaths[i], "not_completed");
        if (!v.ok)
        {
            mo.ok = false;
            mo.failures.push_back(smallNames[i] + ": " + v.reason);
        }
    }

    const auto classes = static_cast<unsigned>(std::max<std::size_t>(1, classSet.size()));
    const auto& h = fin.hwm;
    const unsigned poolsOpenMax = static_cast<unsigned>(envInt("R6775_POOLS_OPEN_MAX", 13));
    const bool growthRed = h.hwmAdmittedPerClass > 1 || sum.maxOpenPinnedWaiting > 0 ||
                           h.hwmOpenConnsTotal > static_cast<unsigned>(c) * (classes + 1) ||
                           (kind == GKind::Restore && h.hwmPoolsWithOpenConns > poolsOpenMax) ||
                           h.hwmPinnedUrlsWithWork > classes;
    // No yield is registered (X9): the send-stuck window (10 min) is shorter than the 20-min run,
    // so a yield is possible in principle and is reported as such (a finding), not as growth.
    const auto yields = cb::yieldReleases(echo);
    const bool red = rrMixed ?
                         r5.red() :
                         growthRed || d6Red || tau < 0.8 || events.fires() > 0 || !yields.empty();

    RrRow row;
    row.rrCell = rrCellName(kind);
    row.twin = twin;
    row.phase = phase;
    row.cell = cell;
    row.arm = armName(declaredArm());
    row.n = n;
    row.c = c;
    row.s = s;
    row.pre = pre;
    row.durationMs = wallMs;
    row.bytes = bytes;
    row.completed = done.size();
    row.ttfcMs = ttfcMs;
    row.kendallTau = tau;
    row.atRelease = atRelease;
    row.atEnd = atEnd;
    row.axes = axes->summary();
    row.d6 = d6Detail;
    row.mo = mo.ok;
    row.wsEngine = true;
    for (const auto& f: d.files())
    {
        row.quitPointBytes.push_back(twin == "restore" ? std::max<long long>(0, f.progressAtQuit) :
                                                         0);
    }
    row.quitPointTarget =
        ::mega::test::rrbench::quitPointWindow(static_cast<m_off_t>(pre), static_cast<m_off_t>(s))
            .lo;
    auto& ws = row.ws;
    ws.found = fin.found;
    ws.admissionVariant = fin.admissionVariant;
    ws.classes = classes;
    ws.fires = events.fires();
    ws.invalidations = events.invalidations();
    ws.hwmPools = h.hwmPools;
    ws.hwmPinnedPools = h.hwmPinnedPools;
    ws.hwmAdmittedPerClass = h.hwmAdmittedPerClass;
    ws.hwmHeadsPerClass = h.hwmHeadsPerClass;
    ws.hwmPinnedSending = h.hwmPinnedSending;
    ws.hwmPinnedUrlsWithWork = h.hwmPinnedUrlsWithWork;
    ws.hwmOpenConnsPinned = h.hwmOpenConnsPinned;
    ws.hwmOpenConnsTotal = h.hwmOpenConnsTotal;
    ws.hwmPoolsWithOpenConns = h.hwmPoolsWithOpenConns;
    ws.maxOpenPinnedWaiting = sum.maxOpenPinnedWaiting;
    ws.handoffGapMsMedian = gapMedian;
    ws.refreshes = static_cast<long long>(fin.refreshPoolsCount);
    ws.preflightPeak = statsOk ? static_cast<long long>(stats.preflightRequestsPeak) : -1;
    ws.actionQueuePeak = statsOk ? static_cast<long long>(stats.clientActionQueuePeak) : -1;
    if (rrMixed)
    {
        const auto lastSmall = d.finishes().lastCompletion(smallNames);
        const long long smallWallMs =
            lastSmall ?
                std::chrono::duration_cast<std::chrono::milliseconds>(*lastSmall - tStart).count() :
                -1;
        std::ostringstream x;
        x << ",\"small_n\":" << smallN << ",\"small_size\":" << smallSize
          << ",\"small_completed\":" << smallDone << ",\"small_wall_ms\":" << smallWallMs
          << ",\"r5_classes\":" << r5.classes << ",\"r5_pinned_live_max\":" << r5.pinnedLiveMax
          << ",\"r5_busy_max\":" << r5.busyMax << ",\"r5_waiting_max\":" << r5.waitingMax
          << ",\"r5_parked_threads_max\":" << r5.parkedThreadsMax
          << ",\"r5_waiting_violations\":" << r5.waitingViolations;
        row.extra = x.str();
    }
    writeRow(row);

    if (twin == "fresh")
    {
        // The fresh twin is a reference for the bench comparison: no verdict of its own.
        EXPECT_TRUE(reportVerdict(cell + "_fresh", Expectation{}, red, "summary above"));
        EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
        return;
    }
    const Arm arm = declaredArm();
    if ((arm == Arm::A0 || arm == Arm::A0r) && kind == GKind::Restore &&
        h.hwmOpenConnsPinned < static_cast<unsigned>(0.8 * c * n))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotReproduced,
                                "a0 growth gate: hwmOpenConnsPinned=" +
                                    std::to_string(h.hwmOpenConnsPinned) + " < 0.8*C*N");
    }
    if (rrMixed)
    {
        const std::string detail =
            "r5Red=" + std::to_string(r5.red()) + " classes=" + std::to_string(r5.classes) +
            r5.detail + " smallCompleted=" + std::to_string(smallDone) + "/" +
            std::to_string(smallN) + " growthRed=" + std::to_string(growthRed) +
            " d6Red=" + std::to_string(d6Red);
        EXPECT_TRUE(reportVerdict(cell, Expectation{'R', '-', '-', 'G'}, red, detail)) << detail;
        EXPECT_EQ(smallDone, smallN) << "small fresh files did not complete in the window";
        EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
        return;
    }
    const Expectation e = kind == GKind::Restore ? Expectation{'R', '-', 'R', 'G'} :
                          kind == GKind::Mixed   ? Expectation{'R', '-', '-', 'G'} :
                                                   Expectation{'-', '-', '-', 'G'};
    EXPECT_TRUE(reportVerdict(cell,
                              e,
                              red,
                              "growthRed=" + std::to_string(growthRed) + " d6Red=" +
                                  std::to_string(d6Red) + " " + cb::yieldGateText(yields)));
    EXPECT_TRUE(mo.ok) << "MO: " << mo.str();
}

// G-restore2 (a0 pilot first): S1 stages N files; S2 restores them, adds M fresh files and holds
// one class-Y file paused alone in its pool for 150 s, then quits; S3 restores for 300 s. Distinct
// pinned URLs in S3 <= N + M + 1 + organic refreshes of S2 (<= 1); a0 pilot: >= 4 organic refreshes
// in S2 and >= N + 4 eager pinned pools in S3, else NOT_REPRODUCED.
void runGRestore2(::SdkTest& t)
{
    const std::string cell = "G_Restore2";
    const int n = static_cast<int>(envInt("R6775_N", 10));
    const int m = static_cast<int>(envInt("R6775_M", 10));
    const auto s = static_cast<std::size_t>(envInt("R6775_S_MIB", 24)) * kMiB;
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, distinctFiles(n, s));
    ASSERT_NO_FATAL_FAILURE(d.prepare());
    ASSERT_NO_FATAL_FAILURE(d.stage());
    ASSERT_NO_FATAL_FAILURE(d.recordQuitPoint());
    // S2.
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, -1));
    d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    ASSERT_TRUE(d.waitValid(60));
    Snapshot b;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), b, 10) && b.found && b.bounds.size() >= 2);
    const auto classY =
        std::max<std::size_t>(b.bounds[0] ? static_cast<std::size_t>(b.bounds[0] / 2) : kMiB,
                              2 * kMiB);
    std::unique_ptr<::mega::MegaNode> folderNode{d.api().getNodeByHandle(d.folder())};
    ASSERT_TRUE(folderNode);
    auto options = makeDefaultUploadOptions();
    std::vector<fs::path> extra;
    auto removeExtra = ::mega::makeScopedDestructor(
        [&extra]()
        {
            for (const auto& p: extra)
            {
                std::error_code ignore;
                fs::remove(p, ignore);
            }
        });
    const std::string stamp = std::to_string(Clock::now().time_since_epoch().count());
    extra.push_back(fs::absolute(u8path_compat("r6775_g2_y_" + stamp + ".bin")));
    sdk_test::createRandomFile(extra.back(), classY);
    // Slow uploads down until the class-Y file is bound and paused: it must not finish first.
    d.api().setMaxUploadSpeed(200000);
    d.api().startUpload(path_u8string(extra.back()), folderNode.get(), nullptr, &options, nullptr);
    for (int i = 0; i < m; ++i)
    {
        extra.push_back(
            fs::absolute(u8path_compat("r6775_g2_m_" + stamp + "_" + std::to_string(i) + ".bin")));
        sdk_test::createRandomFile(extra.back(), s);
        d.api().startUpload(path_u8string(extra.back()),
                            folderNode.get(),
                            nullptr,
                            &options,
                            nullptr);
    }
    const std::string yName = extra.front().filename().string();
    WsUploadTransferSnapshot y;
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&]()
        {
            const auto snaps = snapshotsByName(d.api(), 5);
            const auto it = snaps.find(yName);
            if (it == snaps.end() || it->second.serializedWsSessionUrl.empty())
            {
                return false;
            }
            y = it->second;
            return true;
        },
        60000))
        << "the class-Y file never bound";
    ASSERT_TRUE(pauseByTag(d.api(), y.tag, true));
    d.api().setMaxUploadSpeed(-1);
    {
        Snapshot sy;
        ASSERT_TRUE(fetchRestoreSnapshot(d.api(), sy, 10) && sy.found);
        for (const auto& p: sy.pools)
        {
            if (p.url == y.serializedWsSessionUrl && p.numPoolFiles > 1)
            {
                WS_RESTORE_FAIL_INVALID(InvalidCode::SamePool,
                                        "the paused class-Y file is not alone in its pool");
            }
        }
    }
    Snapshot s2a;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s2a, 10) && s2a.found);
    std::this_thread::sleep_for(std::chrono::seconds(150));
    Snapshot s2b;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), s2b, 10) && s2b.found);
    const auto organic = s2b.refreshPoolsCount - s2a.refreshPoolsCount;
    // S3.
    ASSERT_NO_FATAL_FAILURE(d.quitAndRelaunch());
    ASSERT_NO_FATAL_FAILURE(d.apply(8, -1));
    d.release();
    std::set<std::string> distinctPinned;
    unsigned maxPinnedPools = 0;
    const auto t0 = Clock::now();
    while (msSince(t0) < 300000)
    {
        Snapshot sn;
        if (fetchRestoreSnapshot(d.api(), sn, 5) && sn.found)
        {
            unsigned pinned = 0;
            for (const auto& p: sn.pools)
            {
                if (p.pinned)
                {
                    distinctPinned.insert(p.urlh);
                    pinned += p.retiring ? 0 : 1;
                }
            }
            maxPinnedPools = std::max(maxPinnedPools, pinned);
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    const Arm arm = declaredArm();
    if ((arm == Arm::A0 || arm == Arm::A0r) &&
        (organic < 4 || maxPinnedPools < static_cast<unsigned>(n + 4)))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotReproduced,
                                "a0 pilot: organic=" + std::to_string(organic) +
                                    " eagerPinnedS3=" + std::to_string(maxPinnedPools));
    }
    const auto bound = static_cast<std::size_t>(n + m + 1) + std::min<std::uint64_t>(organic, 1);
    const bool red = distinctPinned.size() > bound;
    const std::string detail = "organicS2=" + std::to_string(organic) +
                               " distinctPinnedS3=" + std::to_string(distinctPinned.size()) +
                               " bound=" + std::to_string(bound) +
                               " maxPinnedPoolsS3=" + std::to_string(maxPinnedPools);
    writeSummary("[R6775_GCELL] cell=" + cell + " " + detail);
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', '-', '-', 'G'}, red, detail)) << detail;
}

// G-churn (shaped 10 Mbit/s outside the process): F0 (class Y, alone) paused when bound, 12 large
// files in class X for 330 s. a0 pilot: >= 6 refreshes, >= 80 % rotations and classWithWork +
// retiring >= 6, else NOT_REPRODUCED. GREEN: 0 refreshes while F0 is paused; slope of
// classWithWork + retiringWithWork <= 0.01/s.
void runGChurn(::SdkTest& t)
{
    const std::string cell = "G_Churn";
    const int n = static_cast<int>(envInt("R6775_N", 12));
    const auto s = static_cast<std::size_t>(envInt("R6775_S_MIB", 256)) * kMiB;
    const int w = static_cast<int>(envInt("R6775_W_S", 330));
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    ScopedWsCellLogEcho echo(cell);
    ::mega::MegaApi& api = *t.megaApi[0];
    ASSERT_TRUE(setMaxConnections(api, 8));
    Snapshot b;
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&api, &b]()
        {
            return fetchRestoreSnapshot(api, b, 5) && b.found && b.bounds.size() >= 2;
        },
        60000));
    const auto ySize = b.bounds[0] ? static_cast<std::size_t>(b.bounds[0] / 2) : kMiB;
    RestoreDriver d(t, cell, {});
    std::vector<fs::path> paths;
    auto removeLocal = ::mega::makeScopedDestructor(
        [&paths, &t]()
        {
            (void)t.synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
            for (const auto& p: paths)
            {
                std::error_code ignore;
                fs::remove(p, ignore);
            }
        });
    std::unique_ptr<::mega::MegaNode> root{api.getRootNode()};
    ASSERT_TRUE(root);
    auto options = makeDefaultUploadOptions();
    const std::string stamp = std::to_string(Clock::now().time_since_epoch().count());
    paths.push_back(fs::absolute(u8path_compat("r6775_churn_f0_" + stamp + ".bin")));
    sdk_test::createRandomFile(paths.back(), ySize);
    api.startUpload(path_u8string(paths.back()), root.get(), nullptr, &options, nullptr);
    const std::string f0 = paths.back().filename().string();
    WsUploadTransferSnapshot y;
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&]()
        {
            const auto snaps = snapshotsByName(api, 5);
            const auto it = snaps.find(f0);
            if (it == snaps.end() || it->second.serializedWsSessionUrl.empty())
            {
                return false;
            }
            y = it->second;
            return true;
        },
        60000));
    ASSERT_TRUE(pauseByTag(api, y.tag, true));
    for (int i = 0; i < n; ++i)
    {
        paths.push_back(fs::absolute(
            u8path_compat("r6775_churn_x_" + stamp + "_" + std::to_string(i) + ".bin")));
        sdk_test::createRandomFile(paths.back(), s);
        api.startUpload(path_u8string(paths.back()), root.get(), nullptr, &options, nullptr);
    }
    WsgCensus census(api, cell);
    census.start();
    Snapshot s0;
    ASSERT_TRUE(fetchRestoreSnapshot(api, s0, 10) && s0.found);
    std::set<std::string> classUrls;
    std::vector<std::pair<double, double>> series; // (t s, classWithWork + retiringWithWork)
    unsigned maxWork = 0;
    const auto t0 = Clock::now();
    while (msSince(t0) < w * 1000LL)
    {
        Snapshot sn;
        if (fetchRestoreSnapshot(api, sn, 5) && sn.found)
        {
            const auto cs = summariseSnapshot(sn, nullptr);
            const unsigned work = cs.classWithWork + cs.retiringWithWork;
            maxWork = std::max(maxWork, work);
            series.emplace_back(static_cast<double>(msSince(t0)) / 1000.0, work);
            for (const auto& p: sn.pools)
            {
                if (!p.pinned)
                {
                    classUrls.insert(p.urlh);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    census.stop();
    Snapshot s1;
    ASSERT_TRUE(fetchRestoreSnapshot(api, s1, 10) && s1.found);
    const auto refreshes = s1.refreshPoolsCount - s0.refreshPoolsCount;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (const auto& [x, v]: series)
    {
        sx += x;
        sy += v;
        sxx += x * x;
        sxy += x * v;
    }
    const double k = static_cast<double>(series.size());
    const double den = k * sxx - sx * sx;
    const double slope = den > 0 ? (k * sxy - sx * sy) / den : 0.0;
    const double rotations = refreshes ? static_cast<double>(classUrls.size()) /
                                             static_cast<double>(refreshes + b.bounds.size()) :
                                         0.0;
    const Arm arm = declaredArm();
    if ((arm == Arm::A0 || arm == Arm::A0r) && (refreshes < 6 || rotations < 0.8 || maxWork < 6))
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotReproduced,
                                "a0 pilot: refreshes=" + std::to_string(refreshes) +
                                    " rotations=" + std::to_string(rotations) +
                                    " maxWork=" + std::to_string(maxWork));
    }
    const bool red = refreshes > 0 || slope > 0.01;
    const std::string detail = "refreshes=" + std::to_string(refreshes) +
                               " classUrls=" + std::to_string(classUrls.size()) +
                               " maxWork=" + std::to_string(maxWork) +
                               " slopePerS=" + std::to_string(slope);
    writeSummary("[R6775_GCELL] cell=" + cell + " " + detail);
    EXPECT_TRUE(reportVerdict(cell, Expectation{'R', '-', '-', 'G'}, red, detail)) << detail;
}

// I10 (process 2 of the cross-build pair): restore a session staged by a v10.21.0 build (the
// URL-age stage phase: R6775_DIR/{stage.txt,session.txt,files/}) on the candidate. No crash or
// hang at load; restarted files have their URL cleared and no pinned pool; kept URLs <= 1 per
// class; MO on every file; the key fingerprint (restore hook) equals the node's; a file past the
// MAC fold (an unmarked folded cache) restarts from 0 and completes with a correct meta-MAC.
void runI10(::SdkTest& t)
{
    const std::string cell = "I10";
    const std::string dir = envStr("R6775_DIR");
    ASSERT_FALSE(dir.empty() || dir.front() != '/') << "R6775_DIR must be absolute";
    SplitSession sp(t, fs::path{dir});
    ASSERT_NO_FATAL_FAILURE(sp.configure(/*login=*/false));
    RestartOracle ro(cell);
    ScopedWsCellLogEcho echo(cell, /*forwardToMacGapWatch=*/true);
    ScopedTransferRestoredRecorder restored;
    RestoreDriver d(t, cell, {});
    std::string session;
    ASSERT_TRUE(d.readStageState(sp.dir(), session)) << "no staged state in R6775_DIR";
    ASSERT_NO_FATAL_FAILURE(d.relaunch(session.c_str(), splitRelaunch()));
    d.adoptFolder();
    ASSERT_NO_FATAL_FAILURE(d.apply(8, -1));
    ASSERT_TRUE(resetHighWaterMarks(d.api()));
    const auto tRelease = d.release();
    ASSERT_FALSE(::testing::Test::HasFailure());
    // Validity: every staged file restored (on its URL or restarted on a class pool).
    std::map<std::string, WsUploadTransferSnapshot> atLoad;
    ASSERT_TRUE(::SdkTest::WaitFor(
        [&]()
        {
            atLoad = snapshotsByName(d.api(), 10);
            for (const auto& f: d.files())
            {
                if (!atLoad.count(f.name))
                {
                    return false;
                }
            }
            return true;
        },
        60000))
        << invalidMessage(InvalidCode::Staging, "not every staged file was restored");
    for (auto& f: d.files())
    {
        f.tag = atLoad[f.name].tag;
    }
    unsigned stalls = 0;
    unsigned pinnedOnRestarted = 0;
    std::map<std::string, long long> minProgress;
    ClassCounter classes;
    const auto tags = restoredTags(d.files());
    while (msSince(tRelease) < 900000 && d.finishes().completed(d.names()) < d.names().size())
    {
        if (!clientBarrier(d.api(), 10))
        {
            ++stalls;
        }
        const auto snaps = snapshotsByName(d.api(), 5);
        Snapshot sn;
        const bool e1 = fetchRestoreSnapshot(d.api(), sn, 5) && sn.found;
        if (e1)
        {
            classes.note(sn, tags);
        }
        for (const auto& f: d.files())
        {
            const auto it = snaps.find(f.name);
            if (it == snaps.end())
            {
                continue;
            }
            const auto p = static_cast<long long>(it->second.progressCompleted);
            minProgress[f.name] = minProgress.count(f.name) ? std::min(minProgress[f.name], p) : p;
            const bool restarted = it->second.serializedWsSessionUrl != f.url;
            if (restarted && e1)
            {
                // A restarted file uses no pinned pool: counted only when the file itself is bound
                // to a pinned pool of its old URL (the kept files of that URL may use that pool).
                const auto* e = findFileByTag(sn, f.tag);
                pinnedOnRestarted +=
                    (e && e->bound && e->urlh == f.urlh && pinnedPoolOfUrlh(sn, f.urlh)) ? 1 : 0;
                if (e && e->keySnapshotted)
                {
                    ro.recordAfter(*e);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    Snapshot fin;
    ASSERT_TRUE(fetchRestoreSnapshot(d.api(), fin, 10) && fin.found);
    const MoResult mo = verifyRestoredFiles(d.api(), ro, d, &restored);
    std::ostringstream detail;
    bool foldRed = false;
    for (const auto& f: d.files())
    {
        if (f.spec.size > 150 * kMiB && f.progressAtQuit > 0)
        {
            const bool fromZero = minProgress[f.name] < f.progressAtQuit / 2;
            foldRed = foldRed || !fromZero;
            detail << " fold{prog=" << f.progressAtQuit << " minAfter=" << minProgress[f.name]
                   << " restartedFromZero=" << fromZero << "}";
        }
    }
    const unsigned nClasses = classes.count(d.files());
    // No yield is registered here: a yield is reported as such, not as a fan-out.
    const auto yields = cb::yieldReleases(echo);
    const bool red = stalls > 0 || pinnedOnRestarted > 0 ||
                     fin.hwm.hwmPinnedUrlsWithWork > nClasses || foldRed || !mo.ok ||
                     !yields.empty();
    detail << " " << cb::yieldGateText(yields) << " stalls=" << stalls
           << " pinnedOnRestarted=" << pinnedOnRestarted << " classes=" << nClasses << " "
           << hwmString(fin.hwm) << " completed=" << d.finishes().completed(d.names()) << "/"
           << d.names().size() << " mo=" << (mo.ok ? "ok" : "FAIL");
    writeSummary("[R6775_GCELL] cell=" + cell + detail.str());
    EXPECT_TRUE(reportVerdict(cell, Expectation{'-', '-', '-', 'G'}, red, detail.str()));
    EXPECT_TRUE(mo.ok) << "MO/RO: " << mo.str();
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadRestoreTest, G_Restore)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.G_Restore___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runGCell(*this, GKind::Restore);
#endif
}

TEST_F(SdkWsUploadRestoreTest, G_Mixed)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.G_Mixed___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runGCell(*this, GKind::Mixed);
#endif
}

TEST_F(SdkWsUploadRestoreTest, B_Mixclass)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.B_Mixclass___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runGCell(*this, GKind::Mixclass);
#endif
}

// RR-Mixed (bench, extended-local): R6775_N restored files (default 20 x R6775_S_MIB) waiting
// beside R6775_SMALL_N (default 1000) fresh files of R6775_SMALL_KIB (default 128) KiB. Each
// waiting restored pool holds 1 parked thread and 0 connections, also after setMaxConnections(4)
// and (8) (R5); the row carries the mixed workload's throughput and the MassNotify-relevant
// counters (preflight and client action queue peaks, pool refreshes). run_bench.sh --rr Mixed.
TEST_F(SdkWsUploadRestoreTest, RR_Mixed)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.RR_Mixed___";
    WS_RESTORE_REQUIRE_HOOKS();
#ifndef NDEBUG
    WS_RESTORE_REQUIRE_EXTENDED();
    runGCell(*this, GKind::RrMixed);
#endif
}

TEST_F(SdkWsUploadRestoreTest, G_Restore2)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.G_Restore2___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runGRestore2(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, G_Churn)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.G_Churn___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runGChurn(*this);
#endif
}

TEST_F(SdkWsUploadRestoreTest, I10)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.I10___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runI10(*this);
#endif
}

// =============================================================================================
// NetSwitch_Netns_C3 (mobile, local): a network switch mid-upload of a restore at C=3. The shaped
// runner (R6775_SHAPING=8mbit, the client in a network namespace) applies it outside the process
// on request (R6775_NETSWITCH_DIR): the client moves to a new source address and the old address's
// path is dropped silently, so every connection opened before the switch goes silent while new
// ones work, as in a Wi-Fi to cellular switch the app learns about late.
// Criteria (every arm): every file completes; MO (strict meta-MAC through the re-send route, RO on
// a restart); every admitted pinned pool with bytes in flight at the switch fires within MF's
// window and then advances (MP) before the app's late network-change call
// (retryPendingConnections(true)). The switch comes once every admitted pinned pool with bytes in
// flight has published a real gate window (not the floor) for 2 s, re-checked right before it
// (else INVALID_STAGING after 120 s). The call comes once every such pool fired and had 20 s to
// advance (20 s after the switch when there is none), and at the latest when the newest window
// of every pool that has not fired yet + 20 s has passed, at least R6775_NETSWITCH_NOTIFY_S (90 s),
// at most W_MAX + 20 s, re-read at every poll; a target that publishes the floor before its fire
// ends the cell INVALID_STAGING. Pinned pools without admission have no pinned watchdog to judge:
// they recover at the late call.
// =============================================================================================

#ifndef NDEBUG
namespace
{

namespace cb = ::mega::test::wsupload::restore::cellsb;

// Asks the runner for a switch (`req.<id>`) and waits for its answer (`done.<id>`).
bool requestNetSwitch(const std::string& dir, const int id, std::string& answer)
{
    const fs::path base{dir};
    {
        std::ofstream req(base / ("req." + std::to_string(id)));
        req << "addr\n";
    }
    const auto t0 = Clock::now();
    while (msSince(t0) < 15000)
    {
        std::ifstream done(base / ("done." + std::to_string(id)));
        if (done && std::getline(done, answer) && !answer.empty())
        {
            return answer.rfind("ok ", 0) == 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    answer = "no answer within 15 s";
    return false;
}

cb::Role netSwitchRole(const std::string& id, const cb::SizeRole r, const std::size_t want)
{
    cb::Role x;
    x.id = id;
    x.sizeRole = r;
    x.want = want;
    x.restored = true;
    return x;
}

// Bytes in flight over the OPEN connections of a pool.
std::uint64_t openInFlightBytes(const Snapshot::Pool& p)
{
    std::uint64_t b = 0;
    for (const auto& c: p.conns)
    {
        b += c.readyState == 1 ? c.inFlightBytes : 0;
    }
    return b;
}

void runNetSwitchNetnsC3(::SdkTest& t)
{
    const std::string cell = "NetSwitch_Netns_C3";
    const std::string dir = envStr("R6775_NETSWITCH_DIR");
    if (dir.empty())
    {
        WS_RESTORE_FAIL_INVALID(
            InvalidCode::NotEngaged,
            "R6775_NETSWITCH_DIR is not set (run it through the shaped runner)");
    }
    if (envStr("R6775_SHAPING") != "8mbit")
    {
        WS_RESTORE_FAIL_INVALID(InvalidCode::Shaping,
                                "registered shaping 8mbit, runner applied '" +
                                    envStr("R6775_SHAPING") + "'");
    }
    ASSERT_NO_FATAL_FAILURE(t.getAccountsForTest(1));
    cb::ScopedAckStallWindow ackWindow;
    cb::ScenarioSpec spec;
    spec.cell = cell;
    spec.conns = 3;
    spec.roles = {netSwitchRole("A", cb::SizeRole::Big, 24 * kMiB),
                  netSwitchRole("B", cb::SizeRole::Big, 20 * kMiB),
                  netSwitchRole("C", cb::SizeRole::Small, 4 * kMiB)};
    spec.expect = {'G', '-', '-', 'G'};
    cb::StallScenario sc(t, spec);
    ASSERT_NO_FATAL_FAILURE(sc.setUp());

    // The switch point: every admitted pinned pool with bytes in flight (the pools that will be
    // targets) publishes a real gate window (rateSrc set and not floor, rpBps > 0), one of them for
    // a file with confirmed bytes, in every sample for 2 s, and again in the snapshot read right
    // before the switch. Before the engine's credit samples span 2 s every such pool publishes the
    // floor (1024 B/s, a W_MAX window) or an engine rate of 0: a switch there leaves a target on a
    // window the cell cannot judge.
    const auto readyToSwitch = [](const Snapshot& s, std::string& why)
    {
        bool anyPool = false;
        bool anyConfirmed = false;
        for (const auto& p: s.pools)
        {
            if (!p.pinned || p.retiring || !p.openConns || !p.admitted || !openInFlightBytes(p))
            {
                continue;
            }
            anyPool = true;
            if (p.rateSrc.empty() || p.rateSrc == "floor" || !(p.rpBps > 0))
            {
                why = p.urlh + " rateSrc=" + (p.rateSrc.empty() ? std::string("-") : p.rateSrc) +
                      " rpBps=" + std::to_string(static_cast<long long>(p.rpBps));
                return false;
            }
            for (const auto& f: s.files)
            {
                anyConfirmed = anyConfirmed || (f.urlh == p.urlh && f.confirmed > 0);
            }
        }
        if (!anyPool || !anyConfirmed)
        {
            why = anyPool ? "no confirmed bytes" : "no admitted pinned pool with bytes in flight";
            return false;
        }
        return true;
    };
    const auto triggerFrom = Clock::now();
    std::string notReady = "-";
    Snapshot atSwitch;
    bool ready = false;
    while (!ready && msSince(triggerFrom) < 120000)
    {
        std::optional<Clock::time_point> readySince;
        const bool held = sc.waitFor(
            [&sc, &readySince, &readyToSwitch, &notReady]()
            {
                const auto last = sc.e1().last();
                if (!last || !readyToSwitch(last->s, notReady))
                {
                    readySince.reset();
                    return false;
                }
                readySince = readySince ? readySince : std::optional<Clock::time_point>(last->t);
                return cb::msBetween(*readySince, last->t) >= 2000;
            },
            120000 - msSince(triggerFrom));
        if (!held)
        {
            break;
        }
        ASSERT_TRUE(fetchRestoreSnapshot(sc.api(), atSwitch, 10) && atSwitch.found);
        ready = readyToSwitch(atSwitch, notReady);
    }
    if (!ready)
    {
        sc.cleanup();
        WS_RESTORE_FAIL_INVALID(InvalidCode::Staging,
                                "no switch point within 120 s: every admitted pinned pool with "
                                "bytes in flight needs a published rate that is not the floor "
                                "(last: " +
                                    notReady + ")");
    }
    std::string answer;
    if (!requestNetSwitch(dir, 1, answer))
    {
        sc.cleanup();
        WS_RESTORE_FAIL_INVALID(InvalidCode::NotEngaged, "network switch not applied: " + answer);
    }
    const auto tSwitch = Clock::now();
    printLine("[R6775_NETSWITCH] cell=" + cell + " switch=1 " + answer);

    // Targets: admitted pinned pools with bytes in flight at the switch (E1 state, not the arm).
    struct Target
    {
        std::string id;
        std::string urlh;
        std::uint64_t inFlight = 0;
        long long windowMs = 0; // E1's pool-gate window at the switch (0 = not known)
        long long latestWindowMs = 0; // the window E1 published last (0 = none)
        long long windowMaxMs = 0; // the largest window E1 published since the switch (printed)
    };

    std::vector<Target> targets;
    const long long notifyBaseMs = envInt("R6775_NETSWITCH_NOTIFY_S", 90) * 1000;
    std::string pinnedAtSwitch;
    for (const auto& p: atSwitch.pools)
    {
        if (!p.pinned || p.retiring || !p.openConns)
        {
            continue;
        }
        pinnedAtSwitch += " " + p.urlh + ":admitted=" + (p.admitted ? "1" : "0") +
                          ",open=" + std::to_string(p.openConns) +
                          ",inflight=" + std::to_string(openInFlightBytes(p)) +
                          ",rateSrc=" + (p.rateSrc.empty() ? std::string("-") : p.rateSrc);
        if (!p.admitted || !openInFlightBytes(p))
        {
            continue;
        }
        for (const auto& f: sc.files())
        {
            if (f.urlh == p.urlh)
            {
                Target x;
                x.id = f.role.id;
                x.urlh = p.urlh;
                x.inFlight = openInFlightBytes(p);
                x.windowMs = cb::pinnedWindowMs(atSwitch, p.urlh).value_or(0);
                x.latestWindowMs = x.windowMs;
                x.windowMaxMs = x.windowMs;
                targets.push_back(x);
            }
        }
    }
    // The late call comes after every target had its chance: a target that has fired keeps the
    // call until 20 s after its first fire (its progress window, MP); an unfired one until its
    // latest published window + 20 s (the product fires when the age passes its current window;
    // 20 s for the send progress still draining into the socket buffers); at least the default, at
    // most W_MAX + 20 s. Re-evaluated at every poll.
    constexpr long long notifyCapMs = cb::kWMaxMs + 20000;
    const auto firstFireAfterSwitchMs = [&sc, tSwitch](const std::string& urlh)
    {
        long long first = -1;
        for (const auto& f: sc.events().firesOf(urlh))
        {
            if (f.t >= tSwitch)
            {
                const long long ms = static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(f.t - tSwitch).count());
                first = first < 0 || ms < first ? ms : first;
            }
        }
        return first;
    };
    const auto lateCallMs = [&targets, &firstFireAfterSwitchMs, notifyBaseMs]()
    {
        long long ms = notifyBaseMs;
        for (const auto& x: targets)
        {
            const long long fireMs = firstFireAfterSwitchMs(x.urlh);
            const long long due = fireMs >= 0 ? fireMs + 20000 : x.latestWindowMs + 20000;
            ms = due > ms ? due : ms;
        }
        return ms < notifyCapMs ? ms : notifyCapMs;
    };
    long long notifyAfterMs = lateCallMs();
    printLine("[R6775_NETSWITCH] cell=" + cell +
              " pinnedAtSwitch=" + (pinnedAtSwitch.empty() ? std::string(" -") : pinnedAtSwitch) +
              " targets=" + std::to_string(targets.size()) +
              " notifyAfterMs=" + std::to_string(notifyAfterMs));

    // Silent phase: wait for every target's fire plus its progress window, or the late call. A
    // target that has not fired and publishes the floor (a W_MAX window, beyond the cell's 600 s)
    // cannot be judged: INVALID_STAGING, as the stall cells treat an unregistered floor.
    std::string floorTarget;
    (void)sc.waitFor(
        [&]()
        {
            if (const auto last = sc.e1().last(); last && last->t >= tSwitch)
            {
                for (auto& x: targets)
                {
                    const auto* p = cb::poolOfUrlh(last->s, x.urlh, true);
                    if (p && p->rateSrc == "floor" && firstFireAfterSwitchMs(x.urlh) < 0)
                    {
                        floorTarget = x.id + "[" + x.urlh + "] " +
                                      std::to_string(msSince(tSwitch)) + " ms after the switch";
                        return true;
                    }
                    if (const auto w = cb::pinnedWindowMs(last->s, x.urlh))
                    {
                        x.latestWindowMs = *w;
                        x.windowMaxMs = *w > x.windowMaxMs ? *w : x.windowMaxMs;
                    }
                }
                notifyAfterMs = lateCallMs();
            }
            if (msSince(tSwitch) >= notifyAfterMs)
            {
                return true;
            }
            for (const auto& x: targets)
            {
                bool fired = false;
                for (const auto& f: sc.events().firesOf(x.urlh))
                {
                    fired =
                        fired || (f.t >= tSwitch && Clock::now() - f.t > std::chrono::seconds(20));
                }
                if (!fired)
                {
                    return false;
                }
            }
            return msSince(tSwitch) > 20000;
        },
        notifyCapMs - msSince(tSwitch));
    if (!floorTarget.empty())
    {
        sc.cleanup();
        WS_RESTORE_FAIL_INVALID(InvalidCode::Staging,
                                "target " + floorTarget +
                                    " published the floor window before its fire: the switch "
                                    "came before the engine had a rate history");
    }
    const auto tNotify = Clock::now();
    sc.api().retryPendingConnections(true);
    std::string windows;
    for (const auto& x: targets)
    {
        windows += (windows.empty() ? "" : ",") + x.id + ":" + std::to_string(x.latestWindowMs) +
                   "/" + std::to_string(x.windowMaxMs);
    }
    printLine("[R6775_NETSWITCH] cell=" + cell +
              " notify=retryPendingConnections(true) afterSwitchMs=" +
              std::to_string(msSince(tSwitch)) + " notifyAfterMs=" + std::to_string(notifyAfterMs) +
              " windowLatest/MaxMs=[" + windows + "]");

    const bool allFinished = sc.waitFor(
        [&sc]()
        {
            for (const auto& f: sc.files())
            {
                if (!sc.finished(f.role.id))
                {
                    return false;
                }
            }
            return true;
        },
        600000 - msSince(sc.releasedAt()));

    bool green = allFinished;
    std::string detail = std::string("allFinished=") + (allFinished ? "1" : "0");
    for (const auto& x: targets)
    {
        std::optional<cb::Fire> first;
        for (const auto& f: sc.events().firesOf(x.urlh))
        {
            if (f.t >= tSwitch && f.t <= tNotify)
            {
                first = f;
                break;
            }
        }
        detail += " " + x.id + "[" + x.urlh + " inflight=" + std::to_string(x.inFlight) +
                  " wE1Ms=" + std::to_string(x.windowMs);
        if (!first)
        {
            green = false;
            detail += " NO_FIRE_BEFORE_NOTIFY]";
            continue;
        }
        const cb::RoleFile f = sc.file(x.id);
        const auto fc = cb::checkFire(*first, sc.e1(), sc.events(), sc.echo(), tSwitch, true);
        const auto mp = cb::checkProgress(*first,
                                          *first,
                                          f.tag,
                                          f.name,
                                          f.url,
                                          sc.e1(),
                                          sc.events(),
                                          sc.recorder(),
                                          f.urlh,
                                          f.fileno);
        const bool ok = fc.windowOk && fc.honoured && mp.ok;
        green = green && ok;
        detail +=
            " fireAfterSwitchMs=" +
            std::to_string(
                std::chrono::duration_cast<std::chrono::milliseconds>(first->t - tSwitch).count()) +
            " " + cb::fireCheckText(fc) +
            " MF=" + (fc.windowOk && fc.honoured ? std::string("ok") : "FAIL(" + fc.why + ")") +
            " MP=" + (mp.ok ? "ok" : "FAIL") + "(" + mp.detail + ")]";
    }
    std::set<std::string> restarted;
    std::map<std::string, Clock::time_point> restartAt;
    for (const auto& f: sc.files())
    {
        if (const auto at = sc.recordRestart(f.role.id))
        {
            restarted.insert(f.role.id);
            restartAt[f.role.id] = *at;
        }
    }
    const auto mo = sc.verify(restarted, /*requireAll=*/true, restartAt);
    green = green && mo.ok;
    detail += " restarts=" + std::to_string(restarted.size()) + " MO=" + mo.str();
    EXPECT_TRUE(sc.report(green ? cb::Outcome::Green : cb::Outcome::RedOther, detail)) << detail;
}

} // namespace
#endif // NDEBUG

TEST_F(SdkWsUploadRestoreTest, NetSwitch_Netns_C3)
{
    LOG_info << "___TEST SdkWsUploadRestoreTest.NetSwitch_Netns_C3___";
    WS_RESTORE_REQUIRE_HOOKS();
    WS_RESTORE_REQUIRE_LOCAL();
#ifndef NDEBUG
    runNetSwitchNetnsC3(*this);
#endif
}
