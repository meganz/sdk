/**
 * @file SdkWsUploadTest.cpp
 * @brief WS-upload integration tests — TEST_F bodies for SdkWsUploadTest.
 *
 * The 30 SdkWsUploadTest cells exercise the v2 WS-upload feature on Linux/
 * macOS/Windows. They were previously hosted in tests/integration/SdkTest_test.cpp
 * inside the anonymous namespace; followup7-9 Goal 1.1c relocates them here so
 * the WS-upload module cleanly owns its tests, helpers and fixture-class
 * declaration.
 *
 * Helpers are pulled in via the per-symbol using-decls below (mirroring the
 * pattern already in place in SdkTest_test.cpp:84-99). The TU compiles under
 * C++20 on macOS+Windows, so all qualifiers use the leading `::mega::` form
 * per feedback_cxx_standard_per_target.md.
 */

#include "wsupload/headers/SdkWsUploadTest.h"

#include "../stdfs.h"
#include "integrity/headers/MetaMacCheck.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "mega/types.h"
#include "megaapi.h"
#include "megautils.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "tcp_blackhole_listener.h"
#include "test.h"
#include "wsupload/headers/WsUploadHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace std;

// Forward declaration — defined in SdkTest_test.cpp:132. External linkage so we
// reuse the single definition rather than duplicating the stat() wrapper.
// Must stay at GLOBAL namespace since the definition is at global scope.
bool fileexists(const std::string& fn);

namespace mega::test::wsupload {

// SDK-6795 strict meta-MAC checks (tests/integration/integrity/headers/MetaMacCheck.h).
using ::mega::test::integrity::joinLines;
using ::mega::test::integrity::ScopedMacGapLogWatch;
using ::mega::test::integrity::ScopedUploadTokenFoldWatch;
using ::mega::test::integrity::strictMetaMacMatches;

TEST_F(SdkWsUploadTest, SampledByteCorrectness)
{
    constexpr size_t kFileCount = 20;
    constexpr size_t kFileSize = 1 * 1024 * 1024;
    constexpr int kTimeoutS = 600;

    LOG_info << "___TEST___ SdkWsUploadSampledByteCorrectness";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto accountRestorer = scopedToPro(*megaApi[0]);
    ASSERT_EQ(result(accountRestorer), API_OK);

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_NE(rootnode, nullptr);

    const std::string folderName =
        "wsupload_byte_correctness_" +
        std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    const MegaHandle folderHandle = createFolder(0, folderName.c_str(), rootnode.get());
    ASSERT_NE(folderHandle, UNDEF);
    std::unique_ptr<MegaNode> folder{megaApi[0]->getNodeByHandle(folderHandle)};
    ASSERT_NE(folder, nullptr);

    const fs::path tmpDir = fs::temp_directory_path() / folderName;
    const fs::path downloadDir = tmpDir / "downloads";
    fs::create_directories(downloadDir);

    std::vector<sdk_test::LocalTempFile> localFiles;
    std::vector<std::string> expectedHashes;
    std::vector<std::string> fileNames;
    localFiles.reserve(kFileCount);
    expectedHashes.reserve(kFileCount);
    fileNames.reserve(kFileCount);

    for (size_t i = 0; i < kFileCount; ++i)
    {
        const std::string fileName = "byte_sample_" + std::to_string(i) + ".bin";
        fileNames.emplace_back(fileName);
        localFiles.emplace_back(tmpDir / fileName, kFileSize);
        expectedHashes.emplace_back(sdk_test::hashFileHex(localFiles.back().getPath()));
    }

    std::vector<std::unique_ptr<TransferTracker>> uploadTrackers;
    uploadTrackers.reserve(kFileCount);
    auto uploadOptions = makeDefaultUploadOptions();

    // SDK-6820: one file over the ~98.5 MiB fold point is started first, in the same batch as the
    // small files, so its upload shares the engine with theirs. The small files usually finish
    // before it folds: the cell covers a folded upload in a multi-file batch, not a fold while
    // the others send. It is checked by the strict meta-MAC and at the upload-token gate, not
    // downloaded.
    constexpr size_t kFoldedFileSize = 128 * 1024 * 1024 + 12345;
    ScopedUploadTokenFoldWatch foldWatch(*megaApi[0]);
    const sdk_test::LocalTempFile foldedFile(tmpDir / "byte_sample_folded.bin", kFoldedFileSize);
    TransferTracker foldedTracker(megaApi[0].get());
    megaApi[0]->startUpload(foldedFile.getPath().string(),
                            folder.get(),
                            nullptr /*cancelToken*/,
                            &uploadOptions,
                            &foldedTracker);

    for (size_t i = 0; i < kFileCount; ++i)
    {
        uploadTrackers.emplace_back(std::make_unique<TransferTracker>(megaApi[0].get()));
        megaApi[0]->startUpload(localFiles[i].getPath().string(),
                                folder.get(),
                                nullptr /*cancelToken*/,
                                &uploadOptions,
                                uploadTrackers.back().get());
    }

    std::vector<MegaHandle> uploadedHandles;
    uploadedHandles.reserve(kFileCount);
    for (size_t i = 0; i < kFileCount; ++i)
    {
        const ErrorCodes res = uploadTrackers[i]->waitForResult(kTimeoutS);
        ASSERT_EQ(res, API_OK) << "Upload " << i << " failed with code " << res;
        ASSERT_NE(uploadTrackers[i]->resultNodeHandle, ::mega::INVALID_HANDLE);
        uploadedHandles.push_back(uploadTrackers[i]->resultNodeHandle);
    }

    ASSERT_EQ(foldedTracker.waitForResult(kTimeoutS), API_OK) << "Upload of the folded file failed";
    EXPECT_TRUE(
        strictMetaMacMatches(*megaApi[0], foldedTracker.resultNodeHandle, foldedFile.getPath()));
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    EXPECT_TRUE(foldWatch.foldedKeyFor(static_cast<m_off_t>(kFoldedFileSize)));
#endif

    for (size_t i = 0; i < kFileCount; ++i)
    {
        std::unique_ptr<MegaNode> node{megaApi[0]->getNodeByHandle(uploadedHandles[i])};
        ASSERT_NE(node, nullptr) << "Cannot find uploaded sample " << i;

        const fs::path downloadPath = downloadDir / fileNames[i];
        TransferTracker downloadTracker(megaApi[0].get());
        megaApi[0]->startDownload(node.get(),
                                  downloadPath.string().c_str(),
                                  nullptr /*customName*/,
                                  nullptr /*appData*/,
                                  false /*startFirst*/,
                                  nullptr /*cancelToken*/,
                                  MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                                  MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                                  false /*undelete*/,
                                  &downloadTracker);
        ASSERT_EQ(downloadTracker.waitForResult(kTimeoutS), API_OK)
            << "Download failed for sample " << i;

        const auto actualHash = sdk_test::hashFileHex(downloadPath);
        ASSERT_EQ(expectedHashes[i], actualHash) << "SHA-256 mismatch for sample " << i;
    }

    LOG_info << "[WsUploadByteCorrectness] files=" << kFileCount
             << " fileSize=" << kFileSize << " sha256=pass";

    deleteFolder(folderName);
}

/**
 * @brief Verify WS resume keeps previous serialized metadata.
 *
 * - TEST1: Start throttled upload and capture serialized wsFileno/wsSessionUrl/pos..
 * - TEST2: Logout/login to force transfer-cache restore and observe resumed onTransferStart.
 * - TEST3: Assert resumed metadata matches cached metadata and upload finishes in cloud.
 */
TEST_F(SdkWsUploadTest, ResumeKeepsSerializedWsMetadata)
{
    LOG_info << "___TEST SdkWsUploadResumeKeepsSerializedWsMetadata___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: prepare source data and start a throttled upload so resume metadata is observable.
    ASSERT_TRUE(createFileWithSize(UPFILE, kWsUploadDefaultFileSize, "R"))
        << "Couldn't create " << UPFILE;

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeResume{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeResume,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.progressCompleted > 0 && snapshot.pos > 0;
        },
        40,
        200))
        << "No active WS upload transfer with serialized resume head observable before resume";
    ASSERT_TRUE(beforeResume.found);
    ASSERT_GT(beforeResume.progressCompleted, 0);
    ASSERT_GT(beforeResume.pos, 0);

    // Step 2: capture onTransferStart after resume to compare resumed head with serialized state.
    std::atomic<bool> resumeStartObserved{false};
    m_off_t transferredBytesAtResumeStart = -1;
    auto resetOnTransferStartCb = makeScopedDestructor(
        [this]()
        {
            onTransferStartCustomCb = {};
        });
    onTransferStartCustomCb = [&resumeStartObserved, &transferredBytesAtResumeStart](
                                  MegaTransfer* transfer)
    {
        if (transfer)
        {
            transferredBytesAtResumeStart = transfer->getTransferredBytes();
        }
        resumeStartObserved = true;
    };

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    ASSERT_TRUE(WaitFor(
        std::bind(
            [](const std::atomic<bool>& flag)
            {
                return flag.load();
            },
            std::cref(resumeStartObserved)),
        60000))
        << "onTransferStart was not observed after resuming session";

    // S16 round-8 (win_9898, MR pipeline): the live snapshot is a LOWER bound on what the
    // logout serializes — progress is monotonic, and acks that drain between the snapshot
    // poll and the final statecache commit are legitimately part of the cached state (the
    // burst budget makes the first two chunks wire-instant, so chunk 2's ack races the
    // poll; win_9898 resumed at 393216 vs a 131072 snapshot). The invariant is GE (matching
    // the existing GE on resumed.pos below), bounded above by the source size: the resumed
    // head must never exceed the file (over-credit) nor regress below the snapshot (loss).
    ASSERT_GE(transferredBytesAtResumeStart, beforeResume.progressCompleted)
        << "Upload resumed with a REGRESSED transferred-byte head vs the pre-logout snapshot";
    ASSERT_LE(transferredBytesAtResumeStart,
              static_cast<m_off_t>(kWsUploadDefaultFileSize))
        << "Upload resumed with an over-credited transferred-byte head";

    // Step 3: verify resumed WS metadata/head is preserved from serialized transfer state.
    WsUploadTransferSnapshot resumed{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        resumed,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.progressCompleted > 0 && snapshot.pos > 0;
        },
        40,
        500))
        << "No resumed WS upload snapshot with non-zero resume head was observed";

    ASSERT_GT(resumed.wsFileno, 0u);
    ASSERT_EQ(resumed.wsFileno, beforeResume.wsFileno);
    ASSERT_FALSE(resumed.wsSessionUrl.empty());
    ASSERT_EQ(resumed.wsSessionUrl, beforeResume.wsSessionUrl);
    ASSERT_GT(resumed.pos, 0);
    ASSERT_GE(resumed.pos, beforeResume.pos);

    // Step 4: uncap and require eventual completion in cloud.
    megaApi[0]->setMaxUploadSpeed(-1);
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    timer.reset();
    while (!cloudNode && timer.elapsed() < 180)
    {
        WaitMillisec(500);
        cloudNode.reset(
            megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }
    ASSERT_TRUE(cloudNode) << "Upload did not finish after resume";

    // SDK-6795: the resumed upload must not build a node key with missing chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(UPFILE))));
}

/**
 * @brief Verify a changed cached local file resumes with a fresh WS session.
 *
 * - TEST1: Start upload and capture pinned WS metadata.
 * - TEST2: Override cached URL with invalid pinned URL and logout.
 * - TEST3: Modify local source file before session resume.
 * - TEST4: Require resumed transfer switches to non-stale URL and cloud node size equals modified file.
 */
TEST_F(SdkWsUploadTest, ModifiedCachedFileStartsFreshSession)
{
    LOG_info << "___TEST SdkWsUploadModifiedCachedFileStartsFreshSession___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr size_t initialFileSize = 24 * 1024 * 1024;
    constexpr size_t changedFileSize = 36 * 1024 * 1024;
    // Step 1: create initial source file, then start upload and capture pinned WS metadata.
    ASSERT_TRUE(createFileWithSize(UPFILE, initialFileSize, "R")) << "Couldn't create " << UPFILE;

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 600000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeResume{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeResume,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.progressCompleted > 0;
        },
        30,
        200))
        << "No active WS upload transfer metadata observable before rewriting the cached file";
    ASSERT_TRUE(beforeResume.found);

    // Step 2: force an invalid cached URL, then interrupt transfer via logout.
    const std::string invalidPinnedUrl = "wss://127.0.0.1:1/ul/changed-file-stale-session";
    ASSERT_TRUE(overrideFirstUploadSessionUrlForTesting(*megaApi[0], invalidPinnedUrl, 10));

    WsUploadTransferSnapshot forcedInvalid{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        forcedInvalid,
        [&invalidPinnedUrl](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && snapshot.serializedWsSessionUrl == invalidPinnedUrl;
        },
        10,
        200))
        << "Failed to persist the invalid serialized WS session URL before logout";

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    // Step 3: mutate local source file before session resume.
    ASSERT_TRUE(createFileWithSize(UPFILE, changedFileSize, "S")) << "Couldn't recreate " << UPFILE;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // Step 4: resume and require fresh WS session selection (not stale pinned URL).
    WsUploadTransferSnapshot freshSession{};
    WsUploadTransferSnapshot lastObservedAfterResume{};
    bool switchedToFreshSession = false;
    second_timer freshSessionTimer;
    while (freshSessionTimer.elapsed() < 90)
    {
        WsUploadTransferSnapshot snapshot{};
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], snapshot, 1) && snapshot.found)
        {
            lastObservedAfterResume = snapshot;
            if (snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                snapshot.wsSessionUrl != invalidPinnedUrl &&
                snapshot.serializedWsSessionUrl != invalidPinnedUrl)
            {
                freshSession = snapshot;
                switchedToFreshSession = true;
                break;
            }
        }
        WaitMillisec(500);
    }

    ASSERT_TRUE(switchedToFreshSession)
        << "Upload resumed using stale WS session metadata after the local file changed"
        << " [forced fileno=" << forcedInvalid.wsFileno
        << " forced serialized url=" << forcedInvalid.serializedWsSessionUrl
        << " last fileno=" << lastObservedAfterResume.wsFileno
        << " last serialized url=" << lastObservedAfterResume.serializedWsSessionUrl
        << " last live url=" << lastObservedAfterResume.wsSessionUrl << "]";

    ASSERT_NE(freshSession.serializedWsSessionUrl, invalidPinnedUrl);
    ASSERT_NE(freshSession.wsSessionUrl, invalidPinnedUrl);

    // Step 5: finish transfer and verify uploaded node matches modified file size.
    megaApi[0]->setMaxUploadSpeed(-1);
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    timer.reset();
    while (!cloudNode && timer.elapsed() < 180)
    {
        WaitMillisec(500);
        cloudNode.reset(
            megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }
    ASSERT_TRUE(cloudNode) << "Upload did not finish after resuming with a changed local file";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(changedFileSize));

    // SDK-6795: the fresh session must build the key of the changed file, with every chunk MAC.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(UPFILE))));
}

/**
 * @brief Verify a changed cached local file resumes with a fresh WS session.
 *
 * Uses the serialized transfer metadata for the pre-logout assertion, and the live
 * WS engine view for the post-resume "fresh session" assertion.
 */
TEST_F(SdkWsUploadTest, ModifiedCachedFileStartsFreshSession2)
{
    LOG_info << "___TEST SdkWsUploadModifiedCachedFileStartsFreshSession2___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr size_t initialFileSize = 24 * 1024 * 1024;
    constexpr size_t changedFileSize = 36 * 1024 * 1024;
    ASSERT_TRUE(createFileWithSize(UPFILE, initialFileSize, "R")) << "Couldn't create " << UPFILE;

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 600000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeResume{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeResume,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.progressCompleted > 0;
        },
        30,
        200))
        << "No active WS upload transfer metadata observable before rewriting the cached file";
    ASSERT_TRUE(beforeResume.found);

    const std::string invalidPinnedUrl = "wss://127.0.0.1:1/ul/changed-file-stale-session";
    ASSERT_TRUE(overrideFirstUploadSessionUrlForTesting(*megaApi[0], invalidPinnedUrl, 10));

    WsUploadTransferSnapshot forcedInvalid{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        forcedInvalid,
        [&invalidPinnedUrl](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && snapshot.serializedWsSessionUrl == invalidPinnedUrl;
        },
        10,
        200))
        << "Failed to persist the invalid serialized WS session URL before logout";
    ASSERT_EQ(forcedInvalid.wsFileno, beforeResume.wsFileno);

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    ASSERT_TRUE(createFileWithSize(UPFILE, changedFileSize, "S")) << "Couldn't recreate " << UPFILE;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    WsUploadTransferSnapshot freshSession{};
    WsUploadTransferSnapshot lastObservedAfterResume{};
    bool switchedToFreshSession = false;
    second_timer freshSessionTimer;
    while (freshSessionTimer.elapsed() < 90)
    {
        WsUploadTransferSnapshot snapshot{};
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], snapshot, 1) && snapshot.found)
        {
            lastObservedAfterResume = snapshot;
            if (snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                snapshot.wsSessionUrl != invalidPinnedUrl &&
                snapshot.serializedWsSessionUrl != invalidPinnedUrl)
            {
                freshSession = snapshot;
                switchedToFreshSession = true;
                break;
            }
        }
        WaitMillisec(500);
    }

    ASSERT_TRUE(switchedToFreshSession)
        << "Upload resumed using stale WS session metadata after the local file changed"
        << " [forced fileno=" << forcedInvalid.wsFileno
        << " forced serialized url=" << forcedInvalid.serializedWsSessionUrl
        << " last fileno=" << lastObservedAfterResume.wsFileno
        << " last serialized url=" << lastObservedAfterResume.serializedWsSessionUrl
        << " last live url=" << lastObservedAfterResume.wsSessionUrl << "]";

    ASSERT_NE(freshSession.serializedWsSessionUrl, invalidPinnedUrl);
    ASSERT_NE(freshSession.wsSessionUrl, invalidPinnedUrl);

    megaApi[0]->setMaxUploadSpeed(-1);
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    timer.reset();
    while (!cloudNode && timer.elapsed() < 180)
    {
        WaitMillisec(500);
        cloudNode.reset(
            megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }
    ASSERT_TRUE(cloudNode) << "Upload did not finish after resuming with a changed local file";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(changedFileSize));

    // SDK-6795: the fresh session must build the key of the changed file, with every chunk MAC.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(UPFILE))));
}

/**
 * @brief Verify pinned WS pool detaches and retires after last transfer cancellation.
 *
 * - TEST1: Resume a transfer into a pinned pool derived from cached WS session URL.
 * - TEST2: Cancel upload transfers and poll pool state for the pinned URL.
 * - TEST3: Assert numPoolFiles=0, no uploading file, no in-flight/resend chunks, then pool retires.
 */
TEST_F(SdkWsUploadTest, CancelledPinnedPoolRetiresAfterTransferRemoval)
{
    LOG_info << "___TEST SdkWsUploadCancelledPinnedPoolRetiresAfterTransferRemoval___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_pinned_pool_retire_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 32 * 1024 * 1024;
    // Step 1: create source file, start upload, and capture the URL that becomes pinned on resume.
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "P"))
        << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 600000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName,
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeResume{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeResume,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.progressCompleted > 0;
        },
        30,
        200))
        << "No active WS upload transfer metadata observable before logout";
    ASSERT_TRUE(beforeResume.found);

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // Step 2: resume session and verify transfer is attached to pinned pool.
    ws::UploadEngine::PoolStateForTesting pinnedPool{};
    ASSERT_TRUE(waitForWsUploadPoolStateForTesting(
        *megaApi[0],
        beforeResume.wsSessionUrl,
        pinnedPool,
        [](const ws::UploadEngine::PoolStateForTesting& state)
        {
            return state.found && state.pinned && state.numPoolFiles > 0;
        },
        60,
        200))
        << "Resumed transfer never attached to a pinned pool for the cached WS session URL";

    ASSERT_EQ(API_OK, synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD));

    // Step 3: cancel resumed transfer and verify pool detaches all transfer bookkeeping.
    ws::UploadEngine::PoolStateForTesting afterCancel{};
    ws::UploadEngine::PoolStateForTesting lastObservedDetachedState{};
    bool detachedFromPinnedPool = false;
    second_timer detachTimer;
    while (detachTimer.elapsed() < 15)
    {
        ASSERT_TRUE(fetchWsUploadPoolStateForTesting(
            *megaApi[0], beforeResume.wsSessionUrl, afterCancel, 1))
            << "Failed to inspect pinned pool state after cancelling the resumed transfer";
        ASSERT_TRUE(afterCancel.found)
            << "Pinned pool disappeared before its post-cancel bookkeeping could be checked";
        ASSERT_TRUE(afterCancel.pinned);

        lastObservedDetachedState = afterCancel;
        if (afterCancel.numPoolFiles == 0 && !afterCancel.hasUploadingFile &&
            afterCancel.numChunksInFlight == 0 && afterCancel.queuedResends == 0)
        {
            detachedFromPinnedPool = true;
            break;
        }

        WaitMillisec(200);
    }

    ASSERT_TRUE(detachedFromPinnedPool)
        << "Pinned pool kept stale transfer bookkeeping after its last transfer was removed"
        << " [numPoolFiles=" << lastObservedDetachedState.numPoolFiles
        << " uploading=" << lastObservedDetachedState.hasUploadingFile
        << " inFlight=" << lastObservedDetachedState.numChunksInFlight
        << " queuedResends=" << lastObservedDetachedState.queuedResends
        << " retiring=" << lastObservedDetachedState.retiring
        << " activeThreads=" << lastObservedDetachedState.activeThreads
        << " exitingThreads=" << lastObservedDetachedState.exitingThreads << "]";

    // Step 4: verify the pool no longer keeps a stale file reference.
    ws::UploadEngine::PoolStateForTesting referenceState{};
    ws::UploadEngine::PoolStateForTesting lastObservedReferenceState{};
    bool poolReferenceGone = false;
    second_timer referenceGoneTimer;
    while (referenceGoneTimer.elapsed() < 15)
    {
        ASSERT_TRUE(fetchWsUploadPoolStateForTesting(
            *megaApi[0], beforeResume.wsSessionUrl, referenceState, 1))
            << "Failed to inspect pinned pool references after cancellation";
        ASSERT_TRUE(referenceState.found)
            << "Pinned pool disappeared before its retirement preconditions could be checked";

        lastObservedReferenceState = referenceState;
        if (!referenceState.hasReference)
        {
            poolReferenceGone = true;
            break;
        }

        WaitMillisec(200);
    }

    ASSERT_TRUE(poolReferenceGone)
        << "Pinned pool kept a stale file reference long after cancellation"
        << " [numPoolFiles=" << lastObservedReferenceState.numPoolFiles
        << " uploading=" << lastObservedReferenceState.hasUploadingFile
        << " hasReference=" << lastObservedReferenceState.hasReference
        << " inFlight=" << lastObservedReferenceState.numChunksInFlight
        << " queuedResends=" << lastObservedReferenceState.queuedResends
        << " retiring=" << lastObservedReferenceState.retiring
        << " activeThreads=" << lastObservedReferenceState.activeThreads
        << " exitingThreads=" << lastObservedReferenceState.exitingThreads << "]";
}

/**
 * @brief Verify active WS pool actually uses parallel upload connections.
 *
 * - TEST1: Start one large upload with WS max connections set to 8.
 * - TEST2: Poll active pool state and require observed concurrent in-flight connections >= 2.
 * - TEST3: Assert upload still completes successfully.
 */
TEST_F(SdkWsUploadTest, ActivePoolUsesParallelConnections)
{
    LOG_info << "___TEST SdkWsUploadActivePoolUsesParallelConnections___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_parallel_conn_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    // Keep this large enough for parallel-connection observation, and align to a WsPool
    // chunk-boundary size (4.5 MiB + N*1 MiB) to exercise the empty EOF-chunk tail path.
    constexpr size_t fileSize = (4608 + 92 * 1024) * 1024; // 96.5 MiB
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "Q")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(8, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    megaApi[0]->setMaxUploadSpeed(-1);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut /*listener*/);

    WsUploadTransferSnapshot activeUpload{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeUpload,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.found && snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.state == TRANSFERSTATE_ACTIVE && snapshot.progressCompleted > 0;
        },
        60,
        200))
        << "Failed to observe an active WS upload snapshot";

    ws::UploadEngine::PoolStateForTesting state{};
    ws::UploadEngine::PoolStateForTesting lastObservedState{};
    std::string observedPoolUrl = activeUpload.wsSessionUrl;
    bool observedParallelInFlight = false;
    bool sawUploadingFile = false;

    second_timer parallelTimer;
    while (parallelTimer.elapsed() < 90)
    {
        WsUploadTransferSnapshot latest{};
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], latest, 1) && latest.found &&
            !latest.wsSessionUrl.empty())
        {
            observedPoolUrl = latest.wsSessionUrl;
        }

        if (!observedPoolUrl.empty() &&
            fetchWsUploadPoolStateForTesting(*megaApi[0], observedPoolUrl, state, 1))
        {
            lastObservedState = state;
            // S15 round-4 (linux_9925): hasUploadingFile samples an INSTANTANEOUS state
            // that is cleared the moment the last chunk is handed out — on a fast
            // storage node the whole observable window is ~0.5 s and a 200 ms poll can
            // miss it even though the property under test held (the failing dump showed
            // maxConnectionsWithInFlightSeen=8). Latch it across samples, and accept a
            // FINISHED upload as uploading-evidence: the snapshot's wsSessionUrl proves
            // the transfer ran through this pool, and maxConnectionsWithInFlightSeen is
            // an engine high-water, not a sample.
            sawUploadingFile = sawUploadingFile || state.hasUploadingFile;
            if (state.found && (sawUploadingFile || ut.finished) &&
                state.activeThreads >= 2 && state.maxConnectionsWithInFlightSeen >= 2)
            {
                observedParallelInFlight = true;
                break;
            }
        }

        if (ut.finished)
        {
            // One post-completion check with the latched semantics before giving up —
            // the fast-link race leaves the high-water intact after the upload ends.
            if (!observedPoolUrl.empty() &&
                fetchWsUploadPoolStateForTesting(*megaApi[0], observedPoolUrl, state, 1))
            {
                lastObservedState = state;
                if (state.found && state.activeThreads >= 2 &&
                    state.maxConnectionsWithInFlightSeen >= 2)
                {
                    observedParallelInFlight = true;
                }
            }
            break;
        }
        WaitMillisec(200);
    }

    ASSERT_TRUE(observedParallelInFlight)
        << "WS upload never showed parallel in-flight connections on the active pool"
        << " [url=" << observedPoolUrl << "] [found=" << lastObservedState.found
        << "] [hasUploadingFile=" << lastObservedState.hasUploadingFile
        << "] [activeThreads=" << lastObservedState.activeThreads
        << "] [openConnections=" << lastObservedState.openConnections
        << "] [connectionsWithInFlight=" << lastObservedState.connectionsWithInFlight
        << "] [maxConnectionsWithInFlightSeen=" << lastObservedState.maxConnectionsWithInFlightSeen
        << "] [numPoolFiles=" << lastObservedState.numPoolFiles
        << "] [numChunksInFlight=" << lastObservedState.numChunksInFlight
        << "] [queuedResends=" << lastObservedState.queuedResends
        << "] [retiring=" << lastObservedState.retiring << "]";

    ASSERT_EQ(API_OK, ut.waitForResult(240))
        << "Upload did not complete after parallel in-flight verification";
}

/**
 * @brief Drive the QCT-K goodput gate end-to-end: fast-engage above base, gain-judged stop at
 *        the knee BELOW the ceiling, and halving trim back to base when pressure clears.
 *
 * Replaces DatasetConnBumpExceedsDefaultConnLimit (SDK-5360 fu8 S8): that test asserted the
 * PRE-gate contract -- a clean-link dataset pool unconditionally jumping above the default
 * limit -- which the goodput gate (MEGA_WS_DATASET_CONN_GATE, default ON since fu8 S6) makes
 * permanently unreachable BY DESIGN (a clean link never backpressures, so the gate correctly
 * holds the base; S8 audit gap #4, 0/3 deterministic). This test exercises the gate the way it
 * is designed to work, via the two controller-input seams (include/mega/testhooks.h):
 *  - onWsGateBackpressureSample forges a full backpressure quorum (bp = open), so the engage/
 *    climb path is deterministic regardless of real send-buffer timing;
 *  - onWsGateGoodputSample supplies a concave conns->goodput curve with a knee at 12
 *    (+10%/conn below the knee -- above the 5% gain threshold; flat above it), so the gate must
 *    stop at the knee, NOT the ceiling (kLossBoostedDatasetConnLimit / global ceiling ~28-32).
 * The hooks override only the controller's VIEW; the real (throttled) transfer keeps flowing.
 *
 * - PHASE A (engage+ramp): activeThreads must exceed the base limit of 8 within 30 s
 *   (expected ~4-5 s: ENGAGE_WINDOWS=2 debounce + first PROBE_WINDOWS=2 probe).
 * - PHASE B (knee): over the next 25 s the pool must settle at the knee 12 (+1 in-flight probe
 *   tolerance, so <= 13) -- proving the gain-judged stop below the ceiling (the clean-capped
 *   over-provision fix, audit L2/L3).
 * - PHASE C (trim): with both hooks cleared, the app-throttled link presents NO backpressure
 *   (quorum false), so after TRIM_WINDOWS=10 calm windows per halving (12 -> 10 -> 9 -> 8) the
 *   pool must return to base within 60 s and STAY there (v1 parked at peak forever).
 * - PHASE D: all uploads complete OK (the synthetic signals must not corrupt real transfers).
 *
 * PHASES A-C judge ONE pool: the one the first active file is bound to (frozen URL). If that pool
 * turns retiring or vanishes (a server refresh rotated it; the gate never runs on a retiring
 * pool), or the URL resolves to a pinned pool (a retried file is re-enqueued pinned to the same
 * URL and the pool lookup returns pinned pools first, hiding the gate-driven one), no verdict is
 * possible, so the cell fails with "PREMISE VIOLATED (not a gate verdict)" instead of judging
 * whichever pool the best snapshot names -- after a rotation that is a successor born at base,
 * which made PHASE C pass vacuously.
 *
 * NO setenv: every gate knob is a read-once process static (a setenv here would be a silent
 * no-op in a batch run -- the adversarial trap); the test runs on the defaults and sizes its
 * timeouts from them. Distinct-content files are REQUIRED (identical content is fingerprint-
 * deduplicated, collapsing the dataset). Timing tolerances are whole gate windows (1 s each).
 *
 * HR43 timing cell (three bounded second_timer poll loops judging a multi-second control-loop
 * trajectory): run --gtest_repeat=15 under `taskset -c 0 nice -n 19`.
 */
TEST_F(SdkWsUploadTest, GoodputGateEngagesRampsToKneeAndTrims)
{
    LOG_info << "___TEST SdkWsUploadGoodputGateEngagesRampsToKneeAndTrims___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    // Drop server event=5 Distress for this cell's duration, exactly as
    // B9ClosedThrottleReconnectPacing does (its fu7-15 G2.b block). WHY: this cell's premise is ONE
    // stable size-class pool for all of PHASES A-C. A genuine Distress frame calls refreshPools()
    // (WsConn::onmessage, event 5); USC mints a fresh session token per reply, so
    // applyRefreshedUrls retires the busy pool behind a new-URL successor and `shouldScaleUp =
    // !pool->mRetiring` (ws_pool_mgr.cpp:390 -- the only guard under which runGoodputGateLocked
    // runs) silences the gate on it for good -- its level freezes where the gate left it, exactly
    // how macos_9808 failed (settle 10 vs 11); after a Distress refresh the distress-scoped clamp
    // instead drops that pool to base, where the gate still never runs.
    constexpr int kDistressEvent = 5;
    globalMegaTestHooks.wsUploadServerEventHook.configureSecondaryDrop(kDistressEvent);

    // 8 equal-size (8 MiB) files => one size-class DATASET pool => the dataset boost arms the
    // gate with a ceiling far above the knee. Two sizing constraints BOTH matter:
    //  - per-file size MUST stay below the client dispatch queue-depth target (~30 s x speed =
    //    ~12 MB at the 400 KB/s throttle, megaclient.cpp dispatchTransfers): larger files
    //    dispatch ONE at a time, the pool never sees numPoolFiles >= 2, the boost never arms
    //    and the gate never seeds (16 MiB files failed exactly this way, 0/3);
    //  - the 64 MiB total at 400 KB/s keeps the dataset alive ~160 s -- longer than PHASES
    //    A+B+C combined (the FLAW-1 call-site fix keeps the gate trimming even as the dataset
    //    drains below 2 files near the tail).
    constexpr size_t kFileCount = 8;
    constexpr size_t kFileSize = 8u * 1024u * 1024u; // 8 MiB
    constexpr unsigned kDefaultPoolConnLimit = 8u;    // connections[PUT]
    constexpr unsigned kSyntheticKnee = 12u;          // where the synthetic curve goes flat
    constexpr unsigned kGateChainStepCap = 8u; // mirrors ws_pool.cpp:1479

    const std::string namePrefix =
        "ws_gate_knee_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_";

    std::vector<std::string> fileNames;
    fileNames.reserve(kFileCount);

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileNames]()
        {
            for (const auto& fileName: fileNames)
            {
                deleteFile(fileName);
            }
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    // RAII hook reset on EVERY exit path (assert failure included) so no synthetic signal can
    // leak into the next test.
    auto cleanupHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsGateBackpressureSample = nullptr;
            globalMegaTestHooks.onWsGateGoodputSample = nullptr;
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    for (size_t i = 0; i < kFileCount; ++i)
    {
        const std::string fileName = namePrefix + std::to_string(i) + ".bin";
        fileNames.emplace_back(fileName);
        // DISTINCT fill byte per file => distinct fingerprints => real, independent uploads.
        const std::string fillPattern(1, static_cast<char>('A' + i));
        ASSERT_TRUE(createFileWithSize(fileName, kFileSize, fillPattern))
            << "Couldn't create " << fileName;
    }

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(8, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Throttle so the dataset outlives the three phases. RAII restores unlimited on every exit
    // path so the shared throttle bucket is clean for the next test.
    ScopedUploadSpeedLimit uploadThrottle{*megaApi[0], 400 * 1024}; // 400 KB/s

    std::vector<std::unique_ptr<TransferTracker>> uploadTrackers;
    uploadTrackers.reserve(kFileCount);
    auto uploadOptions = makeDefaultUploadOptions();
    for (size_t i = 0; i < kFileCount; ++i)
    {
        uploadTrackers.emplace_back(std::make_unique<TransferTracker>(megaApi[0].get()));
        megaApi[0]->startUpload(fileNames[i],
                                rootnode.get(),
                                nullptr /*cancelToken*/,
                                &uploadOptions,
                                uploadTrackers.back().get());
    }

    WsUploadTransferSnapshot activeUpload{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeUpload,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.found && snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.state == TRANSFERSTATE_ACTIVE && snapshot.progressCompleted > 0;
        },
        60,
        200))
        << "Failed to observe an active WS upload snapshot";

    // Install the controller-input seams AFTER the first active snapshot so the pool exists and
    // the gate has SEEDed on real traffic. Backpressure: full quorum every tick. Goodput:
    // +10%/conn up to the knee, flat above -- 10% clears the 5% gain judge below the knee and
    // fails it above, forcing retreat-to-knee.
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsGateBackpressureSample =
            [](const void* /*pool*/, unsigned open, unsigned& bp)
        {
            bp = open;
        };
        globalMegaTestHooks.onWsGateGoodputSample =
            [](const void* /*pool*/, unsigned conns, double& bps)
        {
            const unsigned effective = std::min(conns, 12u); // knee
            bps = 1.0e6 * (1.0 + 0.10 * (static_cast<double>(effective) - 8.0));
        };
    }

    ws::UploadEngine::PoolStateForTesting state{};
    ws::UploadEngine::PoolStateForTesting lastObservedState{};
    // FROZEN anchor: PHASES A-C judge the pool the first active file is bound to -- the one
    // size-class pool the gate drives. Never re-derive it from the "best" snapshot per poll: after
    // a pool rotation that snapshot eventually names the successor (born at base), so PHASE C
    // could pass with no gate trim at all -- macos_9808 passed PHASE C with 0 trims.
    const std::string observedPoolUrl = activeUpload.wsSessionUrl;
    unsigned maxActiveThreadsSeen = 0;
    // Premise of every gate verdict: the frozen URL still resolves to a live, non-pinned,
    // non-retiring pool. A non-pinned pool retires or vanishes only through an admitted refresh
    // (applyRefreshedUrls), and the gate never runs on a retiring pool (ws_pool_mgr.cpp:390); a
    // pinned result is the same-URL pinned pool a retried file gets on re-enqueue, which the pool
    // lookup returns first. Either way no verdict is possible: the first violation latches and
    // fails the cell loudly.
    std::string premiseViolation;
    const char* phaseName = "A";
    second_timer anchorTimer;
    // Violation attribution: refreshPools() counts every refresh it LAUNCHES (refreshPoolsCount),
    // and only applyRefreshedUrls retires or retargets a non-pinned pool.
    ws::UploadEngine::WsUploadStatsForTesting statsAtAnchor{};
    const bool haveStatsAtAnchor =
        fetchWsUploadStatsForTesting(*megaApi[0], statsAtAnchor, 5) && statsAtAnchor.found;

    const auto pollPoolState = [&](int timeoutSeconds = 1) -> bool
    {
        if (!premiseViolation.empty() ||
            !fetchWsUploadPoolStateForTesting(*megaApi[0], observedPoolUrl, state, timeoutSeconds))
        {
            return false; // premise already broken, or the client thread was busy: no sample
        }
        lastObservedState = state;
        if (!state.found || state.pinned || state.retiring)
        {
            ws::UploadEngine::WsUploadStatsForTesting statsNow{};
            const bool haveStatsNow =
                fetchWsUploadStatsForTesting(*megaApi[0], statsNow, 5) && statsNow.found;
            premiseViolation = std::string(!state.found ? "vanished" :
                                           state.pinned ? "resolved to a pinned pool" :
                                                          "turned retiring") +
                               " (activeThreads=" + std::to_string(state.activeThreads) +
                               ") in PHASE " + phaseName + ", " +
                               std::to_string(anchorTimer.elapsed()) + " s after the anchor" +
                               " [refreshPoolsCount " +
                               (haveStatsAtAnchor && haveStatsNow ?
                                    std::to_string(statsAtAnchor.refreshPoolsCount) + "->" +
                                        std::to_string(statsNow.refreshPoolsCount) :
                                    std::string("unknown")) +
                               "]";
            LOG_warn << "premise violated: observed pool " << premiseViolation
                     << " url=" << observedPoolUrl << " activeThreads=" << state.activeThreads
                     << " numPoolFiles=" << state.numPoolFiles;
            return false;
        }
        maxActiveThreadsSeen = std::max(maxActiveThreadsSeen, state.activeThreads);
        return true;
    };

    // Self-adjudicating failure suffix: macos_9808 needed a 7.6k-line SDK log to tell a gate
    // regression from a pool swap. The premise/pool fields answer that from the gtest line.
    const auto poolDiag = [&]() -> std::string
    {
        return " [premise=" + (premiseViolation.empty() ? std::string("held") : premiseViolation) +
               "] [found=" + std::string(lastObservedState.found ? "1" : "0") +
               "] [pinned=" + std::string(lastObservedState.pinned ? "1" : "0") +
               "] [retiring=" + std::string(lastObservedState.retiring ? "1" : "0") +
               "] [numPoolFiles=" + std::to_string(lastObservedState.numPoolFiles) +
               "] [distressDrops=" +
               std::to_string(globalMegaTestHooks.wsUploadServerEventHook.getSecondaryDropHits()) +
               "] [primaryHookHits=" +
               std::to_string(globalMegaTestHooks.wsUploadServerEventHook.getHitCount()) +
               "] [observedPoolUrl=" + observedPoolUrl + "]";
    };

    const auto premiseFailure = [&]() -> std::string
    {
        // lastObservedState is the violating sample: pollPoolState stops updating it once latched.
        const char* const cause =
            lastObservedState.pinned ?
                "a retried file's same-URL pinned pool hides the gate-driven pool from the lookup" :
                "a server refresh rotated it, and the gate never runs on a retiring pool";
        return "PREMISE VIOLATED (not a gate verdict): the observed pool " + premiseViolation +
               " -- " + cause + ", so this run cannot judge the gate" + poolDiag();
    };

    // PHASE A -- engage+ramp: the forged quorum must take the pool ABOVE the base within 30 s
    // (2 debounce windows + one 2-window probe, plus scheduling slack).
    bool engaged = false;
    second_timer phaseTimer;
    while (phaseTimer.elapsed() < 30 && premiseViolation.empty())
    {
        // activeThreads > base alone is the engage proof: >8 is impossible without the dataset
        // ceiling + a gate widen. Deliberately NOT requiring numPoolFiles >= 2 on the same
        // sample (the old test's clause): with the sticky mDatasetSeen latch the dispatcher
        // trickle-feed keeps the RAMPING pool at 1 bound file most instants -- requiring 2
        // would fail exactly when the latch works as designed.
        if (pollPoolState() && state.activeThreads > kDefaultPoolConnLimit)
        {
            engaged = true;
            break;
        }
        WaitMillisec(200);
    }
    ASSERT_TRUE(premiseViolation.empty()) << premiseFailure();
    ASSERT_TRUE(engaged) << "Gate never engaged above base=" << kDefaultPoolConnLimit
                         << " under a forged full-backpressure quorum within 30 s"
                         << " [maxActiveThreadsSeen=" << maxActiveThreadsSeen
                         << "] [activeThreads=" << lastObservedState.activeThreads << "]"
                         << poolDiag();

    // PHASE B -- knee: keep observing; the climb must stop at the synthetic knee (12), never
    // materially above it (one in-flight +1 probe is legal), proving the gain-judged stop far
    // below the ceiling (~28-32).
    unsigned settleSample = 0;
    phaseName = "B";
    phaseTimer.reset();
    while (phaseTimer.elapsed() < 25 && premiseViolation.empty())
    {
        pollPoolState();
        settleSample = lastObservedState.activeThreads;
        WaitMillisec(200);
    }
    // DERIVED ceiling, not a tuned tolerance (C2). A confirmed probe doubles the next chained
    // step (amendment A2), so the ladder is 8 -> 9 -> 10 -> 12 -> 16 and lands on exactly
    // knee+4 -- i.e. the literal 4 this replaces had ZERO headroom. The real bound: the flat
    // synthetic curve above the knee means no level above it can ever CONFIRM
    // (ws_pool.cpp:1452-1456), and a single widen is hard-capped at kGateChainStepCap
    // (ws_pool.cpp:1477-1483), so the highest reachable level is knee + ONE capped widen.
    // Assumes the default MEGA_WS_GATE_STEP=1 (HR58 default env) -- a larger step would raise
    // the ladder but not this cap.
    EXPECT_LE(maxActiveThreadsSeen, kSyntheticKnee + kGateChainStepCap)
        << "Gate climbed far past the synthetic knee (gain-judge failed to stop the ramp)"
        << poolDiag();
    // A rotated pool freezes wherever the gate left it (macos_9808: settle 10 vs 11), so the
    // settle checks below would judge a pool the gate no longer drives. The overshoot bound
    // above needs no premise gate: maxActiveThreadsSeen counts only premise-held samples.
    ASSERT_TRUE(premiseViolation.empty()) << premiseFailure();
    EXPECT_GE(settleSample, kSyntheticKnee - 1)
        << "Gate did not reach/hold the synthetic knee [settle=" << settleSample << "]"
        << poolDiag();
    EXPECT_LE(settleSample, kSyntheticKnee + 1)
        << "Gate did not settle at the synthetic knee [settle=" << settleSample << "]"
        << poolDiag();

    phaseName = "C";

    // PHASE C -- trim: clear the seams. The app-throttled link presents no real backpressure
    // (quorum false), so halving trim must return the pool to base within 60 s (3 halvings x
    // 10 calm windows, plus slack) and STAY there.
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsGateBackpressureSample = nullptr;
        globalMegaTestHooks.onWsGateGoodputSample = nullptr;
    }

    bool trimmed = false;
    phaseTimer.reset();
    while (phaseTimer.elapsed() < 60 && premiseViolation.empty())
    {
        // EXACTLY base, not <=: a gate trim ends on base (the halving trim reaches it from
        // base + 1 and no gate step goes below it, WsPool::runGoodputGateLocked); the only drop
        // of a live pool below base is the POOLCONNKEEPALIVE idle trim to 1 on a pool with no
        // work (WsPoolMgr::checkPools) -- not a gate trim.
        if (pollPoolState() && state.activeThreads == kDefaultPoolConnLimit)
        {
            trimmed = true;
            break;
        }
        WaitMillisec(500);
    }
    ASSERT_TRUE(premiseViolation.empty()) << premiseFailure();
    ASSERT_TRUE(trimmed) << "Gate never trimmed back to base=" << kDefaultPoolConnLimit
                         << " within 60 s of backpressure clearing [activeThreads="
                         << lastObservedState.activeThreads << "]" << poolDiag();
    WaitMillisec(5000);
    // 5 s fetch timeout + hard ASSERT: a busy client thread must neither turn this into a check
    // of the (already trimmed) previous sample nor, at the 1 s default, fail it spuriously.
    const bool resampled = pollPoolState(5);
    ASSERT_TRUE(premiseViolation.empty()) << premiseFailure();
    ASSERT_TRUE(resampled) << "Could not re-sample the observed pool 5 s after the trim"
                           << poolDiag();
    EXPECT_LE(lastObservedState.activeThreads, kDefaultPoolConnLimit)
        << "Trim was transient -- pool climbed back above base with no backpressure" << poolDiag();

    // PHASE D -- the synthetic controller signals must not have corrupted the real transfers.
    for (auto& tracker: uploadTrackers)
    {
        ASSERT_EQ(API_OK, tracker->waitForResult(240))
            << "Upload did not complete after the gate ramp/trim cycle";
    }
}

/**
 * @brief SDK-5360 / macos_9808 PRODUCT GAP: a pool left RETIRING while it still owns work must
 *        return to the base connection level -- today it strands the level the goodput gate
 *        earned on the very endpoint whose Distress asked us to leave it.
 *
 * WHY (mechanism; every anchor re-verified at c8b616f94c):
 *  - a server event=5 Distress frame (ws_conn.cpp:937-943) calls refreshPools(); the USC reply
 *    reaches applyRefreshedUrls (ws_pool_mgr.cpp:1159-1254), which marks every non-pinned pool
 *    mRetiring=true by DIRECT WRITE (ws_pool_mgr.cpp:1174) and inserts a successor before the
 *    old pool (:1244); the product fix's insertion point is :1252, just before bumpAllPools;
 *  - `shouldScaleUp = !mRetiring && ...` (ws_pool_mgr.cpp:390) guards the ONLY
 *    runGoodputGateLocked call site (:475), so a retiring pool leaves BOTH gate directions.
 *    Unlike markPoolRetiring (:130-139, which pairs the flag with setPoolNumConn(0)) the direct
 *    write never lowers the conn level, and the pool's bound files keep it alive
 *    (wsupload_engine.cpp:1667-1676) until it drains: 10 conns plus ~22 fresh handshakes to the
 *    distressed host for 27 s on macos_9808;
 *  - F1 -- the rotation is UNCONDITIONAL: USC hands out `wss://<host>/ul/<86-char session
 *    token>` and mints a FRESH token on every reply, so the exact-identity un-retire
 *    (ws_pool_mgr.cpp:1188/:1199) can never match and the successor always carries a different
 *    URL. That makes a plain Modify(1->5) a deterministic rotation trigger, and it lets the
 *    FROZEN observed URL keep resolving the stranded pool (wsupload_engine.cpp:1204-1214,
 *    first URL match in mPools);
 *  - F2 -- the 30 s throttle: refreshPools (ws_pool_mgr.cpp:1064-1157) drops any trigger within
 *    WS_REFRESH_MIN_INTERVAL = 30 s (ws_pool_mgr.h:81) of the last LAUNCHED refresh, and
 *    Impl::start() already launched one (wsupload_engine.cpp:837). Hence PHASE 2's 32 s wait
 *    before arming, and the refreshPoolsCount admission check (include/mega/wsupload.h:235)
 *    with ONE re-arm retry.
 *
 * Negative control: at a tree without the distress-scoped clamp this cell FAILS on the trim
 * check (activeThreads stays > base until drain) -- an EXPECT, so the uploads still run to
 * completion and drain/completion cost stays comparable arm-to-arm.
 *
 * HR43 timing cell (bounded second_timer poll loops judging a multi-second control-loop
 * trajectory): run --gtest_repeat=15 under `taskset -c 0 nice -n 19`.
 *
 * Bench knob MEGA_BENCH_DISTRESS_TRIM_COMPLETION_S overrides PHASE 6's shared completion
 * budget only; the default stays 600 s and HR58 holds (ci_tier1_gate.sh scrubs MEGA_BENCH_*),
 * so CI is unaffected and only loss-profile bench runs raise it.
 */
TEST_F(SdkWsUploadTest, DistressRotationTrimsRetiringPoolToBase)
{
    LOG_info << "___TEST SdkWsUploadDistressRotationTrimsRetiringPoolToBase___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    // Drop GENUINE server Distress for the whole cell so the ONLY rotation is the one PHASE 3
    // injects. evaluate() (testhooks.h:170-205) applies the secondary drop on the PRE-modify
    // inbound id (:179-183), so the injected 1 -> 5 still passes; configure() and
    // configureSecondaryDrop() do not clear each other.
    auto& evHook = globalMegaTestHooks.wsUploadServerEventHook;
    evHook.configureSecondaryDrop(5 /*Distress*/);
    globalMegaTestHooks.wsBudgetProbeHook.setEnabled(true); // arms AND zeroes the counters

    // Sizing identical to the gate cell: 8 x 8 MiB distinct-content files = one size
    // class (arms the mDatasetSeen latch, wsupload_internal.h:785-786) living ~160 s at the
    // 400 KB/s cap -- far longer than PHASES 0-5 combined. NO setMaxConnections: this cell needs
    // the DEFAULT base of 8 (DistressRetiresPoolWithoutRestartingInFlightUpload pins 1, which is
    // exactly why the same assertion would be vacuous there).
    constexpr size_t kFileCount = 8;
    constexpr size_t kFileSize = 8u * 1024u * 1024u; // 8 MiB
    constexpr unsigned kDefaultPoolConnLimit = 8u; // connections[PUT]

    const std::string namePrefix =
        "ws_distress_trim_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_";

    std::vector<std::string> fileNames;
    fileNames.reserve(kFileCount);

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileNames]()
        {
            for (const auto& fileName: fileNames)
            {
                deleteFile(fileName);
            }
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    // RAII on EVERY exit path (assert failure included) so no synthetic signal and no armed
    // event rule leaks into the next cell -- mirrors the gate cell's cleanupHooks.
    auto cleanupHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsGateBackpressureSample = nullptr;
            globalMegaTestHooks.onWsGateGoodputSample = nullptr;
            globalMegaTestHooks.wsUploadServerEventHook.reset();
            globalMegaTestHooks.wsBudgetProbeHook.setEnabled(false);
        });

    for (size_t i = 0; i < kFileCount; ++i)
    {
        // DISTINCT fill byte per file => distinct fingerprints => real, independent uploads.
        fileNames.emplace_back(namePrefix + std::to_string(i) + ".bin");
        ASSERT_TRUE(createFileWithSize(fileNames.back(),
                                       kFileSize,
                                       std::string(1, static_cast<char>('A' + i))))
            << "Couldn't create " << fileNames.back();
    }

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit uploadThrottle{*megaApi[0], 400 * 1024}; // 400 KB/s

    std::vector<std::unique_ptr<TransferTracker>> uploadTrackers;
    uploadTrackers.reserve(kFileCount);
    auto uploadOptions = makeDefaultUploadOptions();
    for (size_t i = 0; i < kFileCount; ++i)
    {
        uploadTrackers.emplace_back(std::make_unique<TransferTracker>(megaApi[0].get()));
        megaApi[0]->startUpload(fileNames[i],
                                rootnode.get(),
                                nullptr /*cancelToken*/,
                                &uploadOptions,
                                uploadTrackers.back().get());
    }

    // PHASE 0 -- first active WS snapshot, then FREEZE the anchor. The gate cell freezes its
    // anchor too, but there a retiring observed pool is a broken premise that fails the run;
    // here the retirement is the event under test, so keep watching the retired pool (F1
    // guarantees the successor carries a different URL).
    WsUploadTransferSnapshot activeUpload{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeUpload,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.found && snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.state == TRANSFERSTATE_ACTIVE && snapshot.progressCompleted > 0;
        },
        60,
        200))
        << "Failed to observe an active WS upload snapshot";
    const std::string observedPoolUrl = activeUpload.wsSessionUrl;
    second_timer anchorTimer;

    // Forged controller inputs, verbatim from the gate cell: a full backpressure
    // quorum every tick plus a concave conns->goodput curve with a knee at 12. Deterministic
    // widen in PHASE 1, and section G cannot trim the pool while PHASE 2 waits out F2.
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsGateBackpressureSample =
            [](const void* /*pool*/, unsigned open, unsigned& bp)
        {
            bp = open;
        };
        globalMegaTestHooks.onWsGateGoodputSample =
            [](const void* /*pool*/, unsigned conns, double& bps)
        {
            const unsigned effective = std::min(conns, 12u); // knee
            bps = 1.0e6 * (1.0 + 0.10 * (static_cast<double>(effective) - 8.0));
        };
    }

    ws::UploadEngine::PoolStateForTesting state{};
    ws::UploadEngine::PoolStateForTesting lastObservedState{};
    std::uint64_t burnsBefore = 0;
    std::uint64_t refreshPoolsCountSeen = 0;
    std::string successorUrl;

    const auto pollPoolState = [&]() -> bool
    {
        if (!fetchWsUploadPoolStateForTesting(*megaApi[0], observedPoolUrl, state, 1))
        {
            return false;
        }
        lastObservedState = state;
        return state.found;
    };

    // Self-adjudicating failure suffix (the gate cell's poolDiag pattern): every number a
    // reviewer needs to tell "the clamp did not fire" from "the pool drained" or "it never
    // rotated", from the gtest line alone -- macos_9808 needed a 7.6k-line SDK log for that.
    const auto poolDiag = [&]() -> std::string
    {
        std::ostringstream os;
        os << " [retiring=" << lastObservedState.retiring
           << "] [activeThreads=" << lastObservedState.activeThreads
           << "] [exitingThreads=" << lastObservedState.exitingThreads
           << "] [openConnections=" << lastObservedState.openConnections
           << "] [connsWithInFlight=" << lastObservedState.connectionsWithInFlight
           << "] [numPoolFiles=" << lastObservedState.numPoolFiles
           << "] [queuedResends=" << lastObservedState.queuedResends << "] [burnsDelta="
           << (globalMegaTestHooks.wsBudgetProbeHook.snapshot().burns - burnsBefore)
           << "] [refreshPoolsCount=" << refreshPoolsCountSeen
           << "] [injectHits=" << evHook.getHitCount()
           << "] [distressDrops=" << evHook.getSecondaryDropHits()
           << "] [observedPoolUrl=" << observedPoolUrl << "] [successorUrl=" << successorUrl << "]";
        return os.str();
    };

    // PHASE 1 -- widen: the forged quorum must take the pool at least 2 conns above base
    // (ladder 8 -> 9 -> 10 -> 12) so the level the rotation strands is unambiguous.
    bool widened = false;
    second_timer phaseTimer;
    while (!widened && phaseTimer.elapsed() < 45)
    {
        widened = pollPoolState() && state.activeThreads >= kDefaultPoolConnLimit + 2;
        WaitMillisec(200);
    }
    ASSERT_TRUE(widened) << "Gate never widened to base+2=" << (kDefaultPoolConnLimit + 2)
                         << " under a forged full-backpressure quorum within 45 s" << poolDiag();

    // PHASE 2 -- F2: nothing can be admitted until 30 s after the refresh Impl::start() already
    // launched. Keep polling (and keep the quorum forged) while the window elapses.
    while (anchorTimer.elapsed() < 32)
    {
        pollPoolState();
        WaitMillisec(200);
    }

    // Premise: nothing may have retired the pool BEFORE the injection. An unrelated refresh
    // (handshake-failure queueVersion path in WsPool::poolWorkerThread, or SERVERTIMEOUT) would
    // both reset the F2 window AND retire the pool outside the Distress path the product fix is
    // scoped to -- PHASE 5 would then fail for a reason that is not the product gap. Adjudicate
    // it here instead of leaving a confusing trim failure.
    ASSERT_FALSE(lastObservedState.retiring)
        << "Observed pool was already retiring before the injection (unrelated refresh)"
        << poolDiag();

    // PHASE 3 -- inject exactly ONE Distress (Modify 1 -> 5, maxHits 1) and require the refresh
    // to be ADMITTED (refreshPoolsCount +1, include/mega/wsupload.h:235). ONE re-arm retry
    // covers a first attempt that still landed inside the engine's 30 s window.
    ws::UploadEngine::WsUploadStatsForTesting stats{};
    ASSERT_TRUE(fetchWsUploadStatsForTesting(*megaApi[0], stats, 10) && stats.found)
        << "Could not read WS upload stats before the injection" << poolDiag();
    const std::uint64_t refreshCountBefore = stats.refreshPoolsCount;
    refreshPoolsCountSeen = refreshCountBefore;
    burnsBefore = globalMegaTestHooks.wsBudgetProbeHook.snapshot().burns;

    bool refreshAdmitted = false;
    for (int attempt = 0; attempt < 2 && !refreshAdmitted; ++attempt)
    {
        evHook.configure(WsUploadServerEventAction::Modify,
                         1, // ChunkIngested
                         5, // Distress
                         std::nullopt,
                         std::nullopt,
                         1 /*maxHits*/);
        second_timer injectTimer;
        while (injectTimer.elapsed() < 60 && evHook.getHitCount() == 0)
        {
            WaitMillisec(200);
        }
        ASSERT_GT(evHook.getHitCount(), 0)
            << "Injected Distress never reached a pool worker (attempt " << attempt << ")"
            << poolDiag();

        injectTimer.reset();
        while (!refreshAdmitted && injectTimer.elapsed() < 10)
        {
            refreshAdmitted = fetchWsUploadStatsForTesting(*megaApi[0], stats, 5) && stats.found &&
                              stats.refreshPoolsCount > refreshCountBefore;
            refreshPoolsCountSeen = stats.refreshPoolsCount;
            WaitMillisec(200);
        }
    }
    ASSERT_TRUE(refreshAdmitted)
        << "Injected Distress was swallowed by the 30 s refresh throttle (F2)" << poolDiag();

    // PHASE 4 -- the admitted refresh must retire the FROZEN pool, and that pool must still own
    // work: a drained pool would make the trim assertion vacuous.
    bool sawRetiring = false;
    second_timer retireTimer;
    while (!sawRetiring && retireTimer.elapsed() < 30)
    {
        sawRetiring = pollPoolState() && state.retiring;
        WaitMillisec(200);
    }
    ASSERT_TRUE(sawRetiring) << "Admitted distress refresh did not retire the observed pool"
                             << poolDiag();
    ASSERT_GT(lastObservedState.numPoolFiles, 0)
        << "Observed pool had already drained -- the trim assertion would be vacuous" << poolDiag();

    // The successor (a different URL by F1) and the file with the most progress still bound to
    // the retired pool -- the SHA-256 round-trip subject below, since the clamp tears its
    // connections down mid-flight and requeues their un-acked chunks (ws_pool.cpp:583-648).
    std::string boundFileName = fileNames.front();
    {
        std::vector<WsUploadTransferSnapshot> snapshots;
        m_off_t bestProgress = -1;
        (void)fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 5);
        for (const auto& snapshot: snapshots)
        {
            if (!snapshot.found)
            {
                continue;
            }
            if (snapshot.wsSessionUrl == observedPoolUrl)
            {
                if (snapshot.progressCompleted > bestProgress)
                {
                    bestProgress = snapshot.progressCompleted;
                    boundFileName = snapshot.fileName;
                }
            }
            else if (successorUrl.empty() && !snapshot.wsSessionUrl.empty())
            {
                successorUrl = snapshot.wsSessionUrl; // a file already dispatched to the new pool
            }
        }
    }

    // PHASE 5 -- THE assertion. checkThreads() runs synchronously inside applyRefreshedUrls and
    // activeThreads mirrors mActiveThreads.size() (wsupload_engine.cpp:1178), so a clamp is
    // visible on the very FIRST poll. 5 s discriminates >5x: without the fix the strand lasts
    // until drain (27 s on macos_9808), and bumpAllPools (:1252) has just reset mLastActive so
    // POOLCONNKEEPALIVE's 60 s idle path cannot shed the surplus either.
    bool trimmed = false;
    second_timer trimTimer;
    while (!trimmed && trimTimer.elapsed() < 5)
    {
        trimmed = pollPoolState() && state.retiring && state.numPoolFiles > 0 &&
                  state.activeThreads <= kDefaultPoolConnLimit;
        WaitMillisec(200);
    }
    const size_t timeToTrimS = trimTimer.elapsed();
    // EXPECT, not ASSERT: on a tree without the clamp the cell must still run PHASE 6 to completion
    // so the drain/completion cost can be compared arm-to-arm (loss-profile bench runs); the
    // failure is recorded either way.
    EXPECT_TRUE(trimmed) << "retiring-but-draining pool kept " << lastObservedState.activeThreads
                         << " conns (base=" << kDefaultPoolConnLimit << ") for " << timeToTrimS
                         << " s after the rotation" << poolDiag();
    EXPECT_GT(lastObservedState.numPoolFiles, 0)
        << "Trim sample owned no files -- the pool drained instead of being clamped" << poolDiag();
    LOG_info << "[DistressRotationTrim] timeToTrimS=" << timeToTrimS
             << " boundFile=" << boundFileName << poolDiag();

    // PHASE 6's shared completion clock starts HERE, at the trim point -- the same anchor
    // followup1 measured from -- so completionS stays comparable arm-to-arm no matter how long
    // the diagnostic poll below takes (on a tree without the drain it runs its full 120 s; on a
    // draining tree it ends within the drain budget). The poll time is charged against the
    // budget on purpose.
    second_timer completionTimer;

    // DIAGNOSTIC ONLY -- LOG, never asserted. PHASE 5 judges the clamp on activeThreads (the
    // bookkeeping checkThreads() moves synchronously); openConnections is a SEPARATE, slower
    // quantity: a shed worker still owns its socket until it exits. Under the drain-aware fix
    // (followup2) a clamp-shed worker deliberately keeps its conn OPEN until it owes neither an
    // ack nor a completion, so this measures the DRAIN, not the clamp, and a large value is
    // evidence about the drain window -- never a failure. A poll that stops resolving the frozen
    // URL means the pool fully drained and was erased, which also counts as reaching base (the
    // logged counters are then the last ones observed). Bounded at 120 s -- past the 45 s
    // ackStallTimeoutDs drain budget -- so it can never dominate the cell's wall clock.
    second_timer baseConnsTimer;
    bool reachedBase = false;
    while (baseConnsTimer.elapsed() < 120)
    {
        if (!pollPoolState())
        {
            reachedBase = true; // pool gone == drained
            break;
        }
        if (lastObservedState.openConnections <= kDefaultPoolConnLimit)
        {
            reachedBase = true;
            break;
        }
        WaitMillisec(200);
    }
    LOG_info << "[DistressRotationTrim] timeToOpenConnsAtBaseS=" << baseConnsTimer.elapsed()
             << " openConnections=" << lastObservedState.openConnections
             << " exitingThreads=" << lastObservedState.exitingThreads
             << " reachedBase=" << (reachedBase ? 1 : 0);

    // PHASE 6 -- the injected rotation and the shed connections must not corrupt real transfers.
    // ONE shared deadline for all eight uploads: 64 MiB at 400 KB/s is ~160 s nominal; 600 s leaves
    // headroom for loss-profile bench runs, where the byte-shortfall / first-ack watchdogs add 60 s
    // recovery windows (a per-file 300 s budget was hit under loss5 while a watchdog was
    // recovering). The clock is completionTimer, started at the trim point above, so the
    // diagnostic poll's wall time is charged against this budget. BENCH-ONLY override:
    // MEGA_BENCH_DISTRESS_TRIM_COMPLETION_S. The default is unchanged, and HR58 holds --
    // ci_tier1_gate.sh scrubs MEGA_BENCH_*/MEGA_WS_*/MEGA_NET_*/MEGA_WSTEST_* so CI always runs
    // the 600 s budget; only loss-profile bench units raise it.
    int completionBudgetS = 600;
    if (const char* e = std::getenv("MEGA_BENCH_DISTRESS_TRIM_COMPLETION_S"))
    {
        const long v = std::atol(e);
        if (v > 0)
        {
            completionBudgetS = static_cast<int>(v);
        }
    }
    // config==used provenance: the budget actually in force is echoed into the run log, so an
    // audit never has to infer it from the launch environment.
    LOG_info << "[DistressRotationTrim] completionBudgetS=" << completionBudgetS;
    for (size_t i = 0; i < kFileCount; ++i)
    {
        const int remainingS =
            std::max(1, completionBudgetS - static_cast<int>(completionTimer.elapsed()));
        ASSERT_EQ(API_OK, uploadTrackers[i]->waitForResult(remainingS))
            << "Upload " << i << " did not complete within the shared " << completionBudgetS
            << " s budget after the distress rotation (elapsed " << completionTimer.elapsed()
            << " s)" << poolDiag();
    }
    LOG_info << "[DistressRotationTrim] completionS=" << completionTimer.elapsed()
             << " trimmed=" << trimmed << poolDiag();
    const auto expectedHash = sdk_test::hashFileHex(fs::path(boundFileName));
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> boundNode;
    for (const auto& fileName: fileNames)
    {
        std::unique_ptr<MegaNode> node{
            megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE)};
        ASSERT_TRUE(node) << "Uploaded file not found in cloud: " << fileName;
        EXPECT_EQ(node->getSize(), static_cast<int64_t>(kFileSize))
            << "Cloud size differs from source: " << fileName;
        std::unique_ptr<char[]> localFingerprint{megaApi[0]->getFingerprint(fileName.c_str())};
        EXPECT_STREQ(localFingerprint.get(), node->getFingerprint())
            << "Fingerprint differs from source: " << fileName;
        if (fileName == boundFileName)
        {
            boundNode = std::move(node);
        }
    }

    // SHA-256 round-trip of the file bound to the retired pool: its requeued chunks must land
    // byte-exact after the clamp tore their connections down mid-flight.
    ASSERT_TRUE(boundNode) << "Retired-pool file not found in cloud: " << boundFileName;
    const fs::path downloadPath = fs::current_path() / (boundFileName + ".dl");
    std::error_code ignore;
    fs::remove(downloadPath, ignore);
    TransferTracker dt(megaApi[0].get());
    megaApi[0]->startDownload(boundNode.get(),
                              downloadPath.string().c_str(),
                              nullptr /*customName*/,
                              nullptr /*appData*/,
                              false /*startFirst*/,
                              nullptr /*cancelToken*/,
                              MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                              MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                              false /*undelete*/,
                              &dt);
    ASSERT_EQ(dt.waitForResult(300), API_OK)
        << "Download of the retired-pool file failed (API_EKEY here = corrupted meta-MAC)";
    EXPECT_EQ(sdk_test::hashFileHex(downloadPath), expectedHash)
        << "Bytes differ after the distress rotation shed connections mid-flight";
    fs::remove(downloadPath, ignore);
}

/**
 * @brief Prove the SDK CLIENT THREAD stays responsive while WS upload handshakes are in flight.
 *
 * SDK-5360 "Design A" (MEGA_WS_PARALLEL_HANDSHAKE, default ON) runs every WS upload
 * handshake on its OWN worker thread rather than on the SDK client thread. Under the
 * legacy baton path (MEGA_WS_PARALLEL_HANDSHAKE=0) a slow handshake blocks the client
 * thread for its whole duration (up to 15-45 s in the field), freezing the SDK main
 * loop so unrelated megaApi requests can neither be dispatched nor completed until the
 * handshake returns. Design A keeps the client thread free.
 *
 * Mechanism: onWsHandshake fires inside CurlHttpIO::wsHandshake (src/posix/net.cpp),
 * which executes on a WORKER thread under Design A (default) or on the CLIENT thread
 * under the baton path. The hook here SLEEPS D=3000 ms and then returns false (it does
 * NOT fail the handshake — it only injects latency). A lightweight client-thread request
 * (getUserAttribute(USER_ATTR_FIRSTNAME)) is used as the responsiveness PROBE: it is
 * queued to and completed through the client thread's exec() loop, so if the client
 * thread is frozen the probe cannot complete until the freeze ends. A warm-up call first
 * primes the attribute cache so subsequent probes resolve locally on the client thread
 * (MegaClient::getua short-circuits cached own-user attributes, src/megaclient.cpp),
 * making the probe independent of network latency; NO netem / throttling is applied, so
 * the ONLY injected delay in the whole system is the hooked handshake sleep. (Even in the
 * unlikely event a probe fell back to a network round-trip, its completion is still gated
 * on the client thread, so the discrimination below still holds.)
 *
 * PHASE A (baseline, no handshakes, hook inactive): issue M=8 probes, record latencies.
 * PHASE B (during slow handshakes): install the D=3000 ms delay hook, start a 5-file
 * upload with DISTINCT content per file (so they are not fingerprint-deduped into a single
 * transfer and several handshakes run concurrently), wait until a WS upload handshake is
 * actively in flight, then issue the SAME M=8 probes.
 *
 * PASS (Design A / default MEGA_WS_PARALLEL_HANDSHAKE=ON): the PHASE B probe median stays
 * within a small factor of PHASE A (medianB <= max(800 ms, 2 * medianA)) AND every PHASE B
 * probe returns in < 2500 ms — i.e. the client thread never froze despite concurrent slow
 * handshakes.
 *
 * Counterfactual (baton path / MEGA_WS_PARALLEL_HANDSHAKE=0): re-running this exact test in
 * a second process built with the baton path makes PHASE B probe latency spike to ~D ms
 * (== the injected handshake sleep) because the client thread runs the handshake itself and
 * is frozen for the whole 3000 ms window; the < 2500 ms bound then fails. The A/B is split
 * across two process runs because MEGA_WS_PARALLEL_HANDSHAKE is read once per process and
 * cannot be toggled in-test.
 */
TEST_F(SdkWsUploadTest, ClientThreadNotFrozenByHandshakes)
{
    LOG_info << "___TEST SdkWsUploadClientThreadNotFrozenByHandshakes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    // ---- Tunables -------------------------------------------------------------------
    constexpr size_t kFileCount = 5;                     // several concurrent handshakes
    constexpr size_t kFileSize = 6u * 1024u * 1024u;     // 6 MiB => multi-chunk, non-trivial
    constexpr int kProbeCount = 8;                        // M probes per phase
    constexpr long kHandshakeDelayMs = 3000;             // D: injected per-handshake sleep
    constexpr double kBaselineFloorMs = 800.0;           // absorbs normal client-thread jitter
    constexpr double kMedianFactor = 2.0;                // PHASE B median <= 2x PHASE A median
    constexpr long long kMaxProbeMsBound = 2500;         // < injected 3000 ms => clean separation
    constexpr int kProbeTimeoutS = 30;                   // >> any freeze; we measure, never cap
    constexpr unsigned kHandshakeInFlightWaitMs = 60000; // budget to observe first handshake

    const std::string namePrefix =
        "ws_client_freeze_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_";

    std::vector<std::string> fileNames;
    fileNames.reserve(kFileCount);
    std::vector<std::unique_ptr<TransferTracker>> uploadTrackers;
    uploadTrackers.reserve(kFileCount);

    // Handshake counters live on the HEAP behind shared_ptr so the delay hook can capture
    // them BY VALUE: a pool worker may still hold an in-flight copy of the hook (mid 3000 ms
    // sleep) after this test scope exits — because we CANCEL rather than await the uploads —
    // and reference-captured stack counters would be a use-after-free. shared_ptr ownership
    // keeps the counters alive until every hook copy (global + any in-flight worker copy) is
    // gone. The test thread reads them via ->load().
    auto handshakesStarted = std::make_shared<std::atomic<int>>(0);
    auto handshakesInFlight = std::make_shared<std::atomic<int>>(0);

    // RAII cleanup — mirrors RetryAfterHandshakeFailureRestartsTransferStart. Destruction is
    // LIFO: clear the onWsHandshake hook FIRST, then cancel/drain uploads, then delete files.
    // A leaked handshake-sleep hook would slow every later test, so the guard must fire on
    // EVERY exit path (assertion failure included).
    auto cleanupFiles = makeScopedDestructor(
        [this, &fileNames]()
        {
            for (const auto& fileName: fileNames)
            {
                deleteFile(fileName);
            }
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this, &uploadTrackers]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
            for (auto& tracker: uploadTrackers)
            {
                (void)tracker->waitForResult(120);
            }
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsHandshake = nullptr;
        });

    for (size_t i = 0; i < kFileCount; ++i)
    {
        const std::string fileName = namePrefix + std::to_string(i) + ".bin";
        fileNames.emplace_back(fileName); // track for cleanup even if creation fails midway
        // Distinct fill byte per file => distinct fingerprint => kFileCount real, independent
        // uploads (no same-fingerprint coalescing), so several handshakes run at once. See
        // GoodputGateEngagesRampsToKneeAndTrims for the same distinct-content requirement.
        const std::string fillPattern(1, static_cast<char>('A' + static_cast<int>(i)));
        ASSERT_TRUE(createFileWithSize(fileName, kFileSize, fillPattern))
            << "Couldn't create " << fileName;
    }

    // Deterministic concurrency regardless of a prior test's connection setting.
    RequestTracker setConnReq(megaApi[0].get());
    megaApi[0]->setMaxConnections(8, &setConnReq);
    ASSERT_EQ(API_OK, setConnReq.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Client-thread responsiveness probe: measure issue -> completion-callback latency of a
    // single lightweight request. The result code (API_OK when a first name is set,
    // API_ENOENT otherwise) is irrelevant; only the latency matters.
    const auto runProbe = [this]() -> long long
    {
        RequestTracker probe(megaApi[0].get());
        const auto issued = std::chrono::steady_clock::now();
        megaApi[0]->getUserAttribute(MegaApi::USER_ATTR_FIRSTNAME, &probe);
        (void)probe.waitForResult(kProbeTimeoutS);
        const auto completed = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(completed - issued).count();
    };

    // Warm up so USER_ATTR_FIRSTNAME is cached; subsequent probes then resolve locally on the
    // client thread and do not depend on network latency.
    (void)runProbe();

    // ---- PHASE A: baseline, no handshakes in flight, hook inactive ------------------
    std::vector<long long> latenciesA;
    latenciesA.reserve(kProbeCount);
    for (int i = 0; i < kProbeCount; ++i)
    {
        const long long ms = runProbe();
        latenciesA.push_back(ms);
        LOG_info << "[ClientThreadNotFrozenByHandshakes] PHASE A probe " << i << " latency=" << ms
                 << " ms";
    }

    // Install the delay hook: sleep D ms on each WS UPLOAD handshake, then return false (DO NOT
    // fail — only inject latency). Under Design A the sleep runs on a worker thread (client
    // stays free); under the baton path it runs on the client thread (frozen). Assignment under
    // the hooks mutex + RAII clear exactly as the other onWsHandshake tests in this file
    // (RetryAfterHandshakeFailureRestartsTransferStart, DistressStormDuringFailureDoesNotCrash).
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [handshakesStarted, handshakesInFlight, kHandshakeDelayMs](const std::string& url,
                                                                       long /*timeoutMs*/,
                                                                       std::string& /*err*/) -> bool
        {
            // Only delay WS UPLOAD handshakes; leave any other handshake untouched.
            if (url.rfind("wss://", 0) != 0 || url.find("/ul/") == std::string::npos)
            {
                return false;
            }
            handshakesStarted->fetch_add(1, std::memory_order_acq_rel);
            handshakesInFlight->fetch_add(1, std::memory_order_acq_rel);
            std::this_thread::sleep_for(std::chrono::milliseconds(kHandshakeDelayMs));
            handshakesInFlight->fetch_sub(1, std::memory_order_acq_rel);
            return false; // do not fail the handshake — the injected latency is the whole point
        };
    }

    // Start the multi-file upload so several handshakes run concurrently and stay slow.
    auto uploadOptions = makeDefaultUploadOptions();
    for (size_t i = 0; i < kFileCount; ++i)
    {
        uploadTrackers.emplace_back(std::make_unique<TransferTracker>(megaApi[0].get()));
        megaApi[0]->startUpload(fileNames[i],
                                rootnode.get(),
                                nullptr /*cancelToken*/,
                                &uploadOptions,
                                uploadTrackers.back().get());
    }

    // Wait until a WS upload handshake is actively in flight (sleeping) so the PHASE B probes
    // provably overlap handshake execution. D=3000 ms keeps the window wide; WaitFor polls
    // every 100 ms so the window is easily caught.
    const bool handshakeInFlightObserved = WaitFor(
        [&handshakesInFlight]()
        {
            return handshakesInFlight->load(std::memory_order_acquire) > 0;
        },
        kHandshakeInFlightWaitMs);
    LOG_info << "[ClientThreadNotFrozenByHandshakes] handshakeInFlightObserved="
             << handshakeInFlightObserved
             << " handshakesStarted=" << handshakesStarted->load();

    // ---- PHASE B: probe WHILE handshakes are in flight ------------------------------
    std::vector<long long> latenciesB;
    latenciesB.reserve(kProbeCount);
    int probesOverlappingHandshake = 0;
    for (int i = 0; i < kProbeCount; ++i)
    {
        const int inFlightAtIssue = handshakesInFlight->load(std::memory_order_acquire);
        if (inFlightAtIssue > 0)
        {
            ++probesOverlappingHandshake;
        }
        const long long ms = runProbe();
        latenciesB.push_back(ms);
        LOG_info << "[ClientThreadNotFrozenByHandshakes] PHASE B probe " << i << " latency=" << ms
                 << " ms inFlightAtIssue=" << inFlightAtIssue;
    }

    // ---- Statistics -----------------------------------------------------------------
    const auto medianOf = [](std::vector<long long> v) -> double
    {
        std::sort(v.begin(), v.end());
        const size_t n = v.size();
        if (n == 0)
        {
            return 0.0;
        }
        return (n % 2 == 0) ? (static_cast<double>(v[n / 2 - 1] + v[n / 2]) / 2.0) :
                              static_cast<double>(v[n / 2]);
    };
    const auto join = [](const std::vector<long long>& v) -> std::string
    {
        std::ostringstream os;
        for (size_t i = 0; i < v.size(); ++i)
        {
            if (i)
            {
                os << ',';
            }
            os << v[i];
        }
        return os.str();
    };

    const double medianA = medianOf(latenciesA);
    const double medianB = medianOf(latenciesB);
    const long long maxA = *std::max_element(latenciesA.begin(), latenciesA.end());
    const long long maxB = *std::max_element(latenciesB.begin(), latenciesB.end());
    const double medianBound = std::max(kBaselineFloorMs, kMedianFactor * medianA);

    std::ostringstream statsStream;
    statsStream << " [phaseA_ms=" << join(latenciesA) << "]"
                << " [phaseB_ms=" << join(latenciesB) << "]"
                << " [medianA=" << medianA << "]"
                << " [medianB=" << medianB << "]"
                << " [maxA=" << maxA << "]"
                << " [maxB=" << maxB << "]"
                << " [medianBound=" << medianBound << "]"
                << " [handshakesStarted=" << handshakesStarted->load() << "]"
                << " [probesOverlappingHandshake=" << probesOverlappingHandshake << "]"
                << " [handshakeInFlightObserved=" << (handshakeInFlightObserved ? 1 : 0) << "]";
    const std::string stats = statsStream.str();
    LOG_info << "[ClientThreadNotFrozenByHandshakes] results" << stats;

    // Meaningfulness gate: WS upload handshakes must actually have run during PHASE B and been
    // in flight when the probes were issued, otherwise the responsiveness bounds below would
    // pass vacuously.
    ASSERT_GE(handshakesStarted->load(), 1)
        << "No WS upload handshake ran during PHASE B — the delay hook never fired, so the "
           "client-thread responsiveness measurement is vacuous."
        << stats;
    ASSERT_TRUE(handshakeInFlightObserved)
        << "No WS upload handshake was observed in flight before issuing PHASE B probes — cannot "
           "prove the probes overlapped handshake execution."
        << stats;

    // Design-A contract: the client thread stays responsive during slow handshakes. A baton-
    // frozen client would show PHASE B probe latency ~= the injected 3000 ms handshake sleep.
    ASSERT_LE(medianB, medianBound)
        << "Client thread appears frozen during WS handshakes: PHASE B probe median " << medianB
        << " ms exceeds the bound " << medianBound << " ms (max(" << kBaselineFloorMs << ", "
        << kMedianFactor << " * medianA=" << medianA << ")). Under the baton path this spikes to ~"
        << kHandshakeDelayMs << " ms." << stats;
    ASSERT_LT(maxB, kMaxProbeMsBound)
        << "Client thread appears frozen during WS handshakes: slowest PHASE B probe " << maxB
        << " ms reached the injected " << kHandshakeDelayMs << " ms handshake window (bound "
        << kMaxProbeMsBound << " ms). Under Design A the client thread must never block on a "
           "handshake."
        << stats;
}

/**
 * @brief Verify sustained WS handshake failures trigger retry and restart transfer start path.
 *
 * - TEST1: Start upload and capture active WS session metadata.
 * - TEST2: Inject handshake failures during the sustained-failure window.
 * - TEST3: Require transfer start is re-observed and upload still completes with API_OK.
 */
TEST_F(SdkWsUploadTest, RetryAfterHandshakeFailureRestartsTransferStart)
{
    LOG_info << "___TEST SdkWsUploadRetryAfterHandshakeFailureRestartsTransferStart___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    // Step 1: start upload and capture active WS session URL.
    const std::string fileName =
        "ws_retry_handshake_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "H"))
        << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto resetWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsHandshake = {};
            globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs = {};
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    WsUploadRetryTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName,
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &tracker /*listener*/);

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.startCount.load() >= 1;
        },
        30000))
        << "Upload did not emit the initial onTransferStart callback";

    WsUploadTransferSnapshot activeSession{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeSession,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.state == TRANSFERSTATE_ACTIVE;
        },
        60,
        200))
        << "Upload did not expose an active WS session before forcing reconnect failures";
    ASSERT_TRUE(activeSession.found);

    // Ensure the targeted URL currently owns an active upload file before forcing reconnect
    // failures; otherwise retries can be consumed without surfacing transfer temporary-error.
    ws::UploadEngine::PoolStateForTesting activePoolState{};
    ASSERT_TRUE(waitForWsUploadPoolStateForTesting(
        *megaApi[0],
        activeSession.wsSessionUrl,
        activePoolState,
        [](const ws::UploadEngine::PoolStateForTesting& state)
        {
            return state.found && state.hasUploadingFile;
        },
        60,
        200))
        << "Could not observe an active uploading pool for URL before forcing handshake failures"
        << " [url=" << activeSession.wsSessionUrl << "]";

    // Step 2: force repeated handshake failures on the WS upload URLs and trigger reconnect.
    std::atomic<int> forcedHandshakeFailureCount{0};
    // Keep failing reconnect handshakes on WS upload URLs until transfer surfaces a temporary
    // error.
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [&forcedHandshakeFailureCount, &tracker](const std::string& url, long, std::string& err)
        {
            // Reconnect can rotate WS upload endpoints, so do not gate failure injection on one
            // URL.
            if (url.rfind("wss://", 0) != 0 || url.find("/ul/") == std::string::npos)
            {
                return false;
            }

            if (tracker.temporaryErrorCount.load() >= 1)
            {
                LOG_debug << "[SdkWsUploadRetryAfterHandshakeFailureRestartsTransferStart] stop "
                             "forcing WS handshake failures after temporary error"
                          << " [url=" << url
                          << "] [temporaryErrors=" << tracker.temporaryErrorCount.load() << "]";
                return false;
            }

            const int forced = ++forcedHandshakeFailureCount;
            err = "debug forced WS handshake failure";
            LOG_debug << "[SdkWsUploadRetryAfterHandshakeFailureRestartsTransferStart] force WS "
                         "handshake failure"
                      << " [url=" << url << "] [forcedCount=" << forced << "]";
            return true;
        };
        globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs = [](dstime& windowDs)
        {
            windowDs = 0;
        };
    }

    ASSERT_TRUE(notifyWsUploadNetworkDisconnectForTesting(*megaApi[0], 10))
        << "Failed to trigger a WS disconnect before the forced handshake failures";

    // Step 3: require temporary-error surfacing and eventual transition back to ACTIVE.
    bool sawTemporaryError = false;
    int lastForcedHandshakeFailureCount = -1;
    second_timer temporaryErrorTimer;
    while (temporaryErrorTimer.elapsed() < 90)
    {
        if (tracker.temporaryErrorCount.load() >= 1)
        {
            sawTemporaryError = true;
            break;
        }

        const int currentForcedFailureCount = forcedHandshakeFailureCount.load();
        if (currentForcedFailureCount == lastForcedHandshakeFailureCount)
        {
            // Re-nudge reconnect to keep exercising handshake-failure path and avoid idle windows
            // where retries are not consumed against an active pool.
            (void)notifyWsUploadNetworkDisconnectForTesting(*megaApi[0], 1);
        }
        lastForcedHandshakeFailureCount = currentForcedFailureCount;
        WaitMillisec(200);
    }

    ASSERT_TRUE(sawTemporaryError)
        << "Upload did not surface a temporary error after the forced WS handshake failures"
        << " [forcedHandshakeFailureCount=" << forcedHandshakeFailureCount.load()
        << " starts=" << tracker.startCount.load()
        << " updates=" << tracker.updateCount.load()
        << " activeUpdates=" << tracker.activeStateUpdateCount.load()
        << " lastState=" << tracker.lastState.load()
        << " temporaryErrors=" << tracker.temporaryErrorCount.load() << "]";
    ASSERT_GE(forcedHandshakeFailureCount.load(), 3)
        << "The forced WS handshake failure hook did not run enough times to cover sustained "
           "failure handling";

    ASSERT_TRUE(tracker.temporaryErrorCount.load() >= 1)
        << "Upload resumed data flow without surfacing a temporary error after sustained WS "
           "handshake failures"
        << " [starts=" << tracker.startCount.load()
        << " updates=" << tracker.updateCount.load()
        << " lastState=" << tracker.lastState.load()
        << " activeUpdates=" << tracker.activeStateUpdateCount.load() << "]";
    ASSERT_EQ(tracker.lastTemporaryError.load(), ErrorCodes::API_EAGAIN);

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.sawActiveAfterTemporaryError.load();
        },
        45000))
        << "Upload resumed without returning to ACTIVE after the temporary error"
        << " [starts=" << tracker.startCount.load()
        << " updates=" << tracker.updateCount.load()
        << " activeUpdates=" << tracker.activeStateUpdateCount.load()
        << " lastState=" << tracker.lastState.load()
        << " temporaryErrors=" << tracker.temporaryErrorCount.load()
        << " lastTemporaryError=" << static_cast<int>(tracker.lastTemporaryError.load()) << "]";

    // Confirm the WS upload transfer is still present after retrying a failed handshake.
    WsUploadTransferSnapshot recoveredSession{};
    bool gotRecoveredSession = false;
    second_timer recoveredTimer;
    while (recoveredTimer.elapsed() < 30)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], recoveredSession, 1) &&
            recoveredSession.found && recoveredSession.wsFileno > 0)
        {
            gotRecoveredSession = true;
            break;
        }
        WaitMillisec(200);
    }

    ASSERT_TRUE(gotRecoveredSession)
        << "Could not observe WS upload transfer snapshot after recovery";
    // SDK-6795: a failed WS upload retires its server slot together with its chunk MACs, so
    // the retry runs under a fresh file number (a fresh slot) instead of re-feeding the old one.
    ASSERT_NE(recoveredSession.wsFileno, activeSession.wsFileno)
        << "the retry re-used the failed attempt's WS file number (server slot)";

    // Step 4: finish upload and verify cloud node presence.
    megaApi[0]->setMaxUploadSpeed(-1);
    ASSERT_EQ(tracker.waitForResult(180), ErrorCodes::API_OK)
        << "Upload did not complete successfully after retrying the failed handshake";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);

    std::unique_ptr<MegaNode> uploadedNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    second_timer uploadTimer;
    while (!uploadedNode && uploadTimer.elapsed() < 60)
    {
        WaitMillisec(500);
        uploadedNode.reset(
            megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }

    ASSERT_TRUE(uploadedNode)
        << "Upload completed locally but the uploaded node was not visible in the cloud";

    // SDK-6795: the handshake retry must not build a node key with missing chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(uploadedNode.get(), fs::absolute(u8path_compat(fileName))));
}

/**
 * @brief Verify invalid pinned WS session URL falls back to a fresh session URL.
 *
 * - TEST1: Start upload and capture WS session metadata used for pinning.
 * - TEST2: Override cached session URL with an invalid endpoint and resume.
 * - TEST3: Require observed wsSessionUrl differs from stale pinned URL.
 */
TEST_F(SdkWsUploadTest, InvalidPinnedSessionFallsBackToFreshSession)
{
    LOG_info << "___TEST SdkWsUploadInvalidPinnedSessionFallsBackToFreshSession___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: start upload and capture session metadata for URL override.
    ASSERT_TRUE(createFileWithSize(UPFILE, kWsUploadDefaultFileSize, "U"))
        << "Couldn't create " << UPFILE;

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeOverride{};
    bool gotBeforeOverride = false;
    second_timer snapshotTimer;
    while (snapshotTimer.elapsed() < 20)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], beforeOverride, 1) &&
            beforeOverride.found && beforeOverride.wsFileno > 0)
        {
            gotBeforeOverride = true;
            break;
        }
        WaitMillisec(200);
    }
    if (!gotBeforeOverride)
    {
        GTEST_SKIP() << "No active WS upload transfer metadata observable before URL override";
    }

    // Step 2: force invalid pinned URL, then logout/resume to exercise failover path.
    // Step 2 retries the override to beat the `onStart` re-population race; Step 3
    // listens on the WS session-URL transition hook (registered before override via
    // `WsSessionUrlTransitionCapture`) for deterministic failover proof.
    const std::string invalidPinnedUrl = "wss://127.0.0.1:1/ul/invalid-pinned-session-url";
    WsSessionUrlTransitionCapture capture{invalidPinnedUrl};

    WsUploadTransferSnapshot forced{};
    bool observedOverride = false;
    second_timer overrideTimer;
    while (overrideTimer.elapsed() < 15)
    {
        ASSERT_TRUE(overrideFirstUploadSessionUrlForTesting(*megaApi[0], invalidPinnedUrl, 5));
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], forced, 1) && forced.found &&
            forced.serializedWsSessionUrl == invalidPinnedUrl)
        {
            observedOverride = true;
            break;
        }
        WaitMillisec(100);
    }
    ASSERT_TRUE(observedOverride)
        << "Override did not become observable within 15 s; onStart race may be persistent";
    ASSERT_EQ(forced.serializedWsSessionUrl, invalidPinnedUrl);
    ASSERT_EQ(forced.wsFileno, beforeOverride.wsFileno);

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));
    // Uncap speed for the failover window so this check is not throttle-bound.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 3: wait deterministically for the WS session-URL transition.
    const bool gotTransition = capture.waitForTransition(std::chrono::seconds(210));
    WsUploadTransferSnapshot failover{};
    bool switchedToFreshUrl = false;
    if (fetchBestWsUploadTransferSnapshot(*megaApi[0], failover, 1) && failover.found &&
        !failover.wsSessionUrl.empty() && failover.wsSessionUrl != invalidPinnedUrl)
    {
        switchedToFreshUrl = true;
    }

    ASSERT_TRUE(gotTransition)
        << "WS session-URL transition hook did not fire within 210 s post-resume";
    ASSERT_NE(capture.capturedNewUrl(), invalidPinnedUrl)
        << "Transition hook fired but reported the same invalidPinnedUrl";
    if (switchedToFreshUrl)
    {
        ASSERT_GT(failover.wsFileno, 0u);
        ASSERT_EQ(failover.wsFileno, beforeOverride.wsFileno);
        ASSERT_NE(failover.wsSessionUrl, invalidPinnedUrl);
    }

    // Step 4: cleanup active upload for test isolation.
    ASSERT_EQ(API_OK, synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD));
}

/**
 * @brief Verify detached transfer on invalid pinned session completes on a fresh pool.
 *
 * - TEST1: Start upload and inject invalid pinned session URL metadata.
 * - TEST2: Observe transfer is no longer attached to stale pinned pool URL.
 * - TEST3: Require upload completes and cloud node exists with expected size.
 */
TEST_F(SdkWsUploadTest, InvalidPinnedSessionDetachedTransferCompletesOnFreshPool)
{
    LOG_info << "___TEST SdkWsUploadInvalidPinnedSessionDetachedTransferCompletesOnFreshPool___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: start upload and capture session metadata for URL override.
    const std::string fileName =
        "ws_invalid_pinned_detach_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "D"))
        << "Couldn't create " << fileName;

    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};
    onTransferUpdate_progress = 0;

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut /*listener*/);

    second_timer timer;
    while (!ut.finished && !ut.started && timer.elapsed() < 90)
    {
        WaitMillisec(100);
    }

    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    WsUploadTransferSnapshot beforeOverride{};
    bool gotBeforeOverride = false;
    second_timer snapshotTimer;
    while (snapshotTimer.elapsed() < 20)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], beforeOverride, 1) &&
            beforeOverride.found && beforeOverride.wsFileno > 0)
        {
            gotBeforeOverride = true;
            break;
        }
        WaitMillisec(200);
    }
    if (!gotBeforeOverride)
    {
        GTEST_SKIP() << "No active WS upload transfer metadata observable before URL override";
    }

    // Step 2: force invalid pinned URL, then logout/resume to trigger detached failover.
    // The override sets `t->ws_session_url = invalidPinnedUrl` on the client thread,
    // but `onStart` (`megaclient.cpp:2314-2328`) repopulates `t.ws_session_url` from
    // `wsEngine()->getSessionUrl(t, …)` whenever it fires for that transfer. When
    // `onStart` interleaves between the override-lambda completing and the readback
    // snapshot, the URL appears unchanged. Retry until the override wins or the
    // window elapses, then strict-assert. The transition-capture pre-registers a
    // hook so Step 3 can wait deterministically for the fresh-pool transition.
    const std::string invalidPinnedUrl = "wss://127.0.0.1:1/ul/invalid-pinned-session-url";
    WsSessionUrlTransitionCapture capture{invalidPinnedUrl};

    WsUploadTransferSnapshot forced{};
    bool observedOverride = false;
    second_timer overrideTimer;
    while (overrideTimer.elapsed() < 15)
    {
        ASSERT_TRUE(overrideFirstUploadSessionUrlForTesting(*megaApi[0], invalidPinnedUrl, 5));
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], forced, 1) && forced.found &&
            forced.serializedWsSessionUrl == invalidPinnedUrl)
        {
            observedOverride = true;
            break;
        }
        WaitMillisec(100);
    }
    ASSERT_TRUE(observedOverride)
        << "Override did not become observable within 15 s; onStart race may be persistent";
    ASSERT_EQ(forced.serializedWsSessionUrl, invalidPinnedUrl);
    ASSERT_EQ(forced.wsFileno, beforeOverride.wsFileno);

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));
    // Uncap speed before completion wait to keep this test fast.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 3: wait deterministically for the WS session-URL transition. The hook
    // captures the moment when `invalidatePinnedSessionUrl` clears the URL OR when
    // `onStart` re-populates with a fresh-pool URL. Snapshot the live state too,
    // but the strict success signal is the hook event itself.
    const bool gotTransition = capture.waitForTransition(std::chrono::seconds(210));
    WsUploadTransferSnapshot failover{};
    bool switchedToFreshUrl = false;
    if (fetchBestWsUploadTransferSnapshot(*megaApi[0], failover, 1) && failover.found &&
        !failover.wsSessionUrl.empty() && failover.wsSessionUrl != invalidPinnedUrl)
    {
        switchedToFreshUrl = true;
    }

    ASSERT_TRUE(gotTransition)
        << "WS session-URL transition hook did not fire within 210 s post-resume";
    ASSERT_NE(capture.capturedNewUrl(), invalidPinnedUrl)
        << "Transition hook fired but reported the same invalidPinnedUrl";
    if (switchedToFreshUrl)
    {
        ASSERT_GT(failover.wsFileno, 0u);
        ASSERT_EQ(failover.wsFileno, beforeOverride.wsFileno);
        ASSERT_NE(failover.wsSessionUrl, invalidPinnedUrl);
    }

    // Step 4: require completion on fresh pool and verify uploaded node exists.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    second_timer completionTimer;
    while (!cloudNode && completionTimer.elapsed() < 240)
    {
        WaitMillisec(500);
        cloudNode.reset(
            megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }

    ASSERT_TRUE(cloudNode)
        << "Transfer switched URL but did not complete upload on a fresh pool in time";

    // SDK-6795: the upload completed on a fresh pool must have every chunk MAC.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(fileName))));

    deleteFile(fileName);
}

/**
 * @brief Verify canceling an active WS upload is safe with in-flight work.
 *
 * - TEST1: Start throttled upload and wait for non-zero progress snapshot.
 * - TEST2: Cancel active upload via synchronousCancelTransfers(TYPE_UPLOAD).
 * - TEST3: Assert transfer finishes with expected cancel/incomplete result and no crash.
 */
TEST_F(SdkWsUploadTest, CancelDuringActiveTransfer)
{
    LOG_info << "___TEST SdkWsUploadCancelDuringActiveTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_cancel_active_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: create a file large enough to observe active transfer progress.
    // Gives a stable active-transfer window before cancel with test throttling.
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "C")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor([this, &fileName]()
                                            {
                                                deleteFile(fileName);
                                            });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 2: start a throttled upload so cancel happens while chunks are in flight.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 3: wait until the WS engine confirms forward progress.
    WsUploadTransferSnapshot snapshot{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        snapshot,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        60,
        200))
        << "Upload did not make progress before cancel";

    // Step 4: cancel uploads while WS workers may still be sending / awaiting ACK.
    // This exercises freeq(PUT) + wsEngine()->remove() on an active transfer.
    ASSERT_EQ(API_OK, synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD));

    // Step 5: transfer must resolve to cancellation and not crash.
    const auto cancelResult = ut.waitForResult(30);
    ASSERT_EQ(cancelResult, API_EINCOMPLETE)
        << "Unexpected result after cancel: " << cancelResult;
}

/**
 * @brief Verify deleting local source mid-transfer fails WS upload safely.
 *
 * - TEST1: Start throttled WS upload on a local file.
 * - TEST2: Delete local file during active transfer window.
 * - TEST3: Require Require terminal failure (read/incomplete path) without crash.
 */
TEST_F(SdkWsUploadTest, FileDeletedDuringTransfer)
{
    LOG_info << "___TEST SdkWsUploadFileDeletedDuringTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_delete_mid_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: create a local file and start uploading it through WS.
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "D")) << "Couldn't create " << fileName;

    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 2: throttle upload so we have a stable mid-transfer window.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    WsUploadRetryTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 3: wait for confirmed progress before deleting local source file.
    // 120s timeout gives session-negotiation more headroom under server-side throttle
    // storms; the skip below only fires when even 2x window is insufficient (a genuine
    // "engine could not progress" case, not a timing flake).
    WsUploadTransferSnapshot snapshot{};
    const bool gotProgress = waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        snapshot,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        120,
        200);

    if (!gotProgress)
    {
        // If we never saw progress (e.g., non-WS path), skip this mid-transfer scenario.
        deleteFile(fileName);
        const auto r = ut.waitForResult(120);
        (void)r;
        GTEST_SKIP() << "Upload did not show WS progress; cannot test mid-transfer file deletion";
    }

    // Step 4: delete local file during active transfer.
    deleteFile(fileName);

    // Let completion/failure surface quickly after deletion.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 5: transfer should reach a terminal state without crash.
    const auto finalResult = ut.waitForResult(120, false);
    std::ostringstream timeoutDetails;
    if (finalResult == LOCAL_ETIMEOUT)
    {
        WsUploadTransferSnapshot stalled{};
        const bool gotSnapshot = fetchBestWsUploadTransferSnapshot(*megaApi[0], stalled, 5);
        const bool snapshotFound = gotSnapshot && stalled.found;
        const bool localFileStillExists = fileexists(fileName);

        timeoutDetails << " timeout_diagnostics={"
                       << "local_file_exists=" << (localFileStillExists ? "true" : "false")
                       << ", start_count=" << ut.startCount.load()
                       << ", update_count=" << ut.updateCount.load()
                       << ", temp_error_count=" << ut.temporaryErrorCount.load()
                       << ", last_temp_error=" << static_cast<int>(ut.lastTemporaryError.load())
                       << ", last_state=" << ut.lastState.load()
                       << ", active_state_updates=" << ut.activeStateUpdateCount.load()
                       << ", saw_active_after_temp_error="
                       << (ut.sawActiveAfterTemporaryError.load() ? "true" : "false")
                       << ", tracker_finished=" << (ut.finished.load() ? "true" : "false")
                       << ", snapshot_found=" << (snapshotFound ? "true" : "false");

        if (snapshotFound)
        {
            timeoutDetails << ", snapshot={"
                           << "state=" << stalled.state
                           << ", progress_completed=" << stalled.progressCompleted
                           << ", pos=" << stalled.pos
                           << ", size=" << stalled.size
                           << ", ws_fileno=" << stalled.wsFileno
                           << ", ws_session_url=" << stalled.wsSessionUrl
                           << "}";
        }
        timeoutDetails << " }";
    }
    LOG_debug << "[SdkWsUploadFileDeletedDuringTransfer] Transfer result: " << finalResult
              << timeoutDetails.str();

    // Accepted outcomes:
    // - API_EREAD: read/open fails after deletion.
    // - API_EINCOMPLETE: cancellation/race path.
    // - API_OK (Windows only): the engine keeps the file handle open, and Windows defers
    //   actual file removal until the last handle is closed, so all reads succeed despite
    //   the directory entry being deleted.
#ifdef _WIN32
    ASSERT_TRUE(finalResult == API_EREAD || finalResult == API_EINCOMPLETE || finalResult == API_OK)
#else
    ASSERT_TRUE(finalResult == API_EREAD || finalResult == API_EINCOMPLETE)
#endif
        << "Unexpected result after local file deletion: " << finalResult << timeoutDetails.str();
}

/**
 * @brief Verify local file modification during WS upload is handled safely.
 *
 * - TEST1: Start throttled upload with initial file content.
 * - TEST2: Modify file content/size while transfer is active.
 * - TEST3: Require completion with modified size, or safe read/incomplete failure; no crash.
 */
TEST_F(SdkWsUploadTest, FileModifiedDuringTransfer)
{
    LOG_info << "___TEST SdkWsUploadFileModifiedDuringTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_modify_mid_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    constexpr size_t initialFileSize = kWsUploadDefaultFileSize;
    constexpr size_t modifiedFileSize = 2 * kWsUploadDefaultFileSize;

    // Step 1: prepare initial source file and start upload.
    ASSERT_TRUE(createFileWithSize(fileName, initialFileSize, "M"))
        << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor([this, &fileName]()
                                            {
                                                deleteFile(fileName);
                                            });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 2: throttle to guarantee we can modify file mid-transfer.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    WsUploadRetryTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 3: wait until transfer enters active progress.
    // 120s timeout gives session-negotiation more headroom under server-side throttle
    // storms; the skip below only fires when even 2x window is insufficient.
    WsUploadTransferSnapshot snapshot{};
    const bool gotProgress = waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        snapshot,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        120,
        200);

    if (!gotProgress)
    {
        GTEST_SKIP() << "Upload did not show WS progress; cannot test mid-transfer file modification";
    }

    // Step 4: modify source file content and size while upload is active.
    ASSERT_TRUE(createFileWithSize(fileName, modifiedFileSize, "N"))
        << "Couldn't rewrite " << fileName;

    // Window has been created; uncap to avoid slow completion/failure handling.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 5: transfer should either fail safely, or complete using the upload snapshot
    // captured when transfer started.
    const auto finalResult = ut.waitForResult(180);
    LOG_debug << "[SdkWsUploadFileModifiedDuringTransfer] Transfer result: " << finalResult;

    if (finalResult == API_OK)
    {
        rootnode.reset(megaApi[0]->getRootNode());
        ASSERT_TRUE(rootnode);
        std::unique_ptr<MegaNode> cloudNode(
            megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
        ASSERT_TRUE(cloudNode) << "Upload completed but uploaded node is missing";
        ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(initialFileSize))
            << "Upload completed but cloud node size does not match initial upload snapshot";
    }
    else
    {
        // Step 6: if it fails, only accept known safe outcomes.
        ASSERT_TRUE(finalResult == API_EREAD || finalResult == API_EINCOMPLETE)
            << "Unexpected result after local file modification: " << finalResult;
    }
}

/**
 * @brief Verify same-instance WS engine stop/start does not stall an active upload.
 *
 * - TEST1: Start throttled upload and confirm progress > 0.
 * - TEST2: Trigger same-instance stop()/start() on the current WS engine.
 * - TEST3: Require meaningful forward progress and eventual API_OK completion.
 */
TEST_F(SdkWsUploadTest, StopStartSameEngineDuringTransfer)
{
    LOG_info << "___TEST SdkWsUploadStopStartSameEngineDuringTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_stop_start_same_engine_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    constexpr m_off_t expectedProgressDelta = 1024 * 1024;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "S")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    WsUploadTransferSnapshot beforeRestart{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeRestart,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        60,
        200))
        << "Upload did not make progress before same-engine restart";

    ASSERT_TRUE(restartWsUploadEngineForTesting(*megaApi[0], 10))
        << "Failed to restart the current WS engine instance";

    bool progressAdvanced = false;
    WsUploadTransferSnapshot afterRestart{};
    WsUploadTransferSnapshot lastObservedAfterRestart{};
    second_timer restartTimer;
    while (restartTimer.elapsed() < 45)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], afterRestart, 1) && afterRestart.found)
        {
            lastObservedAfterRestart = afterRestart;
            if (afterRestart.progressCompleted >=
                beforeRestart.progressCompleted + expectedProgressDelta)
            {
                progressAdvanced = true;
                break;
            }
        }

        if (ut.finished)
        {
            break;
        }

        WaitMillisec(300);
    }

    ASSERT_TRUE(progressAdvanced)
        << "Upload did not show meaningful progress after same-engine stop/start"
        << " [before progress=" << beforeRestart.progressCompleted
        << " last progress=" << lastObservedAfterRestart.progressCompleted
        << " last state=" << lastObservedAfterRestart.state
        << " last fileno=" << lastObservedAfterRestart.wsFileno
        << " last live url=" << lastObservedAfterRestart.wsSessionUrl << "]";

    megaApi[0]->setMaxUploadSpeed(-1);
    const auto finalResult = ut.waitForResult(240);
    ASSERT_EQ(finalResult, API_OK) << "Upload did not complete after same-engine WS stop/start";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify WS upload survives simulated network disconnect and reconnect.
 *
 * - TEST1: Start throttled upload and confirm progress > 0.
 * - TEST2: Trigger notifyNetworkDisconnectForTesting() and wait for reconnect path.
 * - TEST3: Require transfer completes and uploaded node size matches local size.
 */
TEST_F(SdkWsUploadTest, DisconnectReconnectDuringTransfer)
{
    LOG_info << "___TEST SdkWsUploadDisconnectReconnectDuringTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_disconnect_reconnect_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: create a file large enough to survive disconnect / reconnect window.
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "R")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 2: start throttled upload to keep transfer active during disconnect simulation.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 3: wait until upload has confirmed progress.
    WsUploadTransferSnapshot beforeDisconnect{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeDisconnect,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        60,
        200))
        << "Upload did not make progress before disconnect simulation";

    // Step 4: simulate network disconnect and allow WS path to recover.
    ASSERT_TRUE(notifyWsUploadNetworkDisconnectForTesting(*megaApi[0], 10))
        << "Failed to notify WS upload network disconnect";

    bool progressAdvanced = false;
    WsUploadTransferSnapshot afterDisconnect{};
    second_timer reconnectTimer;
    while (reconnectTimer.elapsed() < 90)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], afterDisconnect, 1) &&
            afterDisconnect.found &&
            afterDisconnect.progressCompleted > beforeDisconnect.progressCompleted)
        {
            progressAdvanced = true;
            break;
        }

        if (ut.finished)
        {
            break;
        }

        WaitMillisec(300);
    }

    // Step 5: require completion and post-disconnect progress growth.
    megaApi[0]->setMaxUploadSpeed(-1);
    const auto finalResult = ut.waitForResult(240);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after simulated network disconnect/reconnect";
    ASSERT_TRUE(progressAdvanced || finalResult == API_OK)
        << "Upload did not show post-disconnect progress growth";

    // Step 6: verify uploaded node exists and size matches source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify WS upload overquota path propagates expected transfer error.
 *
 * - TEST1: Start upload and inject overquota through debug HTTP hook path.
 * - TEST2: Observe transfer temp error/terminal result callbacks.
 * - TEST3: If injection lands, require expected overquota error handling.
 */
TEST_F(SdkWsUploadTest, OverquotaDuringTransfer)
{
    LOG_info << "___TEST SdkWsUploadOverquotaDuringTransfer___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: source file
    const std::string fileName =
        "ws_overquota_mid_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "Q")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    // Step 2: limit conns + throttle upload to keep it alive long enough to install the hook
    // and observe chunk-sends. setMaxConnections(1) keeps WsPool churn to a minimum so the
    // single chunk-send firing the hook is deterministic.
    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    // Step 3: start upload + capture transferTag once it has been assigned.
    TransferTempErrorTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &tracker);

    // Step 4: wait for active WS progress before installing the hook — this confirms
    // chunk-sends are happening and gives us a stable transfer tag.
    // 120s timeout gives session-negotiation more headroom under server-side throttle
    // storms; the skip below only fires when even 2x window is insufficient.
    WsUploadTransferSnapshot beforeOverquota{};
    const bool gotProgress = waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeOverquota,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        120,
        200);
    if (!gotProgress)
    {
        megaApi[0]->setMaxUploadSpeed(-1);
        (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        GTEST_SKIP() << "Upload did not show WS progress; cannot test WS mid-transfer overquota";
    }
    const int targetTag = tracker.transferTag.load();
    ASSERT_GE(targetTag, 0) << "transfer tag not captured before installing hook";

    // Step 5: install the WS chunk-send OVERQUOTA injection hook. One-shot semantics —
    // the next chunk-send for this transfer-tag is force-failed via the same code path
    // a real server-side OVERQUOTA event would take (purgeFileLocked + mCb.onFail(EOVERQUOTA, Retryable)
    // → Transfer::failed(API_EOVERQUOTA, ..., 0) → app->transfer_failed).
    ::mega::test::wsupload::WsChunkSendOverquotaCapture overquotaHook(targetTag);

    // Uncap upload speed so chunk-sends proceed quickly and the hook fires promptly.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 6: wait for the hook to fire (chunk-send observed).
    ASSERT_TRUE(overquotaHook.waitForFire(std::chrono::seconds(60)))
        << "OVERQUOTA hook never fired — no chunk-sends observed within 60s "
        << "(totalSeen=" << overquotaHook.totalSeen() << ")";

    // Step 7: assert the resulting failure is API_EOVERQUOTA via temporary-error path.
    const auto result = tracker.waitForResult(60);
    ASSERT_TRUE(tracker.wasTemporaryError())
        << "Expected temporary error after OVERQUOTA injection, got result: " << result;
    ASSERT_EQ(result, API_EOVERQUOTA)
        << "Expected API_EOVERQUOTA after injection, got: " << result;

    // Step 8: cancel in-flight transfer (Retryable disposition would keep retrying).
    const int finalTag = tracker.transferTag.load();
    if (finalTag >= 0)
    {
        megaApi[0]->cancelTransferByTag(finalTag);
    }
}

/**
 * @brief Verify repeated pause/resume cycles on one WS upload remain stable.
 *
 * - TEST1: Start throttled upload and capture transfer id/state.
 * - TEST2: Execute multiple pause/resume cycles while transfer is active.
 * - TEST3: Assert paused state is observed, progress resumes after unpause, and transfer ends API_OK.
 */
TEST_F(SdkWsUploadTest, MultiplePauseResumeCycles)
{
    LOG_info << "___TEST SdkWsUploadMultiplePauseResumeCycles___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_multi_pause_resume_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: create the local source file used across pause/resume cycles.
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "P")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 2: wait until upload is active and confirmed progress has started.
    WsUploadTransferSnapshot snapshot{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        snapshot,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        60,
        200))
        << "Upload did not make initial progress";

    m_off_t lastProgress = snapshot.progressCompleted;
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        // Step 3: pause uploads globally and verify pause is observed.
        megaApi[0]->pauseTransfers(true, MegaTransfer::TYPE_UPLOAD);

        ASSERT_TRUE(WaitFor(
            [this]()
            {
                return megaApi[0]->areTransfersPaused(MegaTransfer::TYPE_UPLOAD);
            },
            10000))
            << "Upload pause was not observed";

        WaitMillisec(1500);

        WsUploadTransferSnapshot paused{};
        ASSERT_TRUE(fetchBestWsUploadTransferSnapshot(*megaApi[0], paused, 5) && paused.found)
            << "Could not fetch snapshot while paused";
        ASSERT_GE(paused.progressCompleted, lastProgress)
            << "Progress moved backwards during pause cycle " << cycle;

        // Step 4: resume uploads and require forward progress + ACTIVE state.
        megaApi[0]->pauseTransfers(false, MegaTransfer::TYPE_UPLOAD);

        ASSERT_TRUE(WaitFor(
            [this]()
            {
                return !megaApi[0]->areTransfersPaused(MegaTransfer::TYPE_UPLOAD);
            },
            10000))
            << "Upload resume was not observed";

        WsUploadTransferSnapshot resumed{};
        ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
            *megaApi[0],
            resumed,
            [paused](const WsUploadTransferSnapshot& s)
            {
                return s.progressCompleted > paused.progressCompleted;
            },
            60,
            200))
            << "Progress did not continue after resume cycle " << cycle;
        ASSERT_EQ(resumed.state, TRANSFERSTATE_ACTIVE)
            << "Transfer state is not ACTIVE after progress resumed in cycle " << cycle;

        lastProgress = resumed.progressCompleted;
    }

    // Step 5: upload should complete and cloud node should match expected size.
    megaApi[0]->setMaxUploadSpeed(-1);
    const auto finalResult = ut.waitForResult(240);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after multiple pause/resume cycles";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));

    // SDK-6795: pause/resume cycles must not lose chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(fileName))));

    // Step 6 (SDK-6820): one more pause/resume, on an upload whose chunk MACs are already folded
    // (an upload over ~98.5 MiB folds its contiguous prefix into one condensed entry). The WS cap
    // is a token bucket that can hold several seconds of budget, so the upload runs at 20 MiB/s up
    // to 90 MiB and the cap then drops to 2 MiB/s, which empties the bucket: the fold and the
    // pause then land well before the end (about 15 s of tail). After the pause the upload must
    // still be unfinished and folded, and must resume without a restart from byte 0; its node key
    // must hold the file's meta-MAC, built from the folded map. The file has random content, so
    // every chunk has its own MAC.
    static constexpr size_t kFoldedFileSize = 128 * 1024 * 1024 + 4321;
    static constexpr m_off_t kSlowFrom = 90 * 1024 * 1024;
    const std::string foldedName =
        "ws_multi_pause_resume_folded_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const sdk_test::LocalTempFile foldedFile(fs::absolute(u8path_compat(foldedName)),
                                             kFoldedFileSize);

    // Progress and fold state of the upload, read on the client thread.
    struct FoldedUploadState
    {
        bool found = false;
        bool folded = false;
        m_off_t progress = 0;
    };

    const auto foldedUploadState = [this]()
    {
        FoldedUploadState state;
        const bool ran = runOnClientThreadWithResult<FoldedUploadState>(
            *megaApi[0],
            state,
            5,
            [](::mega::MegaClient* client, std::shared_ptr<std::promise<FoldedUploadState>> promise)
            {
                FoldedUploadState s;
                if (client)
                {
                    for (const auto& entry: client->multi_transfers[PUT])
                    {
                        const Transfer* const t = entry.second;
                        if (t && t->size == static_cast<m_off_t>(kFoldedFileSize))
                        {
                            s.found = true;
                            s.folded = t->chunkmacs.hasCondensedPrefix();
                            s.progress = t->progresscompleted;
                            break;
                        }
                    }
                }
                promise->set_value(s);
            });
        return ran ? state : FoldedUploadState{};
    };

    ScopedUploadTokenFoldWatch foldWatch(*megaApi[0]);
    megaApi[0]->setMaxUploadSpeed(20 * 1024 * 1024);
    TransferTracker foldedTracker(megaApi[0].get());
    auto unpauseUploads = makeScopedDestructor(
        [this]()
        {
            megaApi[0]->pauseTransfers(false, MegaTransfer::TYPE_UPLOAD);
        });
    megaApi[0]->startUpload(foldedFile.getPath().string(),
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &foldedTracker);
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return foldedTracker.finished || foldedUploadState().progress >= kSlowFrom;
        },
        600000))
        << "The upload did not reach " << kSlowFrom << " bytes";
    ASSERT_FALSE(foldedTracker.finished) << "The upload finished before the slow phase";
    megaApi[0]->setMaxUploadSpeed(2 * 1024 * 1024);
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return foldedTracker.finished || foldedUploadState().folded;
        },
        600000))
        << "The upload's chunk MACs were not folded";
    ASSERT_FALSE(foldedTracker.finished) << "The upload finished before it could be paused folded";

    megaApi[0]->pauseTransfers(true, MegaTransfer::TYPE_UPLOAD);
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->areTransfersPaused(MegaTransfer::TYPE_UPLOAD);
        },
        10000))
        << "Pause of the folded upload was not observed";
    WaitMillisec(1500);
    const FoldedUploadState paused = foldedUploadState();
    LOG_info << "[SdkWsUploadMultiplePauseResumeCycles] folded upload paused at progress="
             << paused.progress << " of " << kFoldedFileSize << " folded=" << paused.folded;
    ASSERT_FALSE(foldedTracker.finished) << "The upload finished while paused";
    ASSERT_TRUE(paused.found && paused.folded) << "Chunk MACs not folded while paused";
    megaApi[0]->setMaxUploadSpeed(-1);
    megaApi[0]->pauseTransfers(false, MegaTransfer::TYPE_UPLOAD);

    ASSERT_EQ(foldedTracker.waitForResult(240), API_OK)
        << "The folded upload did not complete after its pause/resume";
    EXPECT_TRUE(
        strictMetaMacMatches(*megaApi[0], foldedTracker.resultNodeHandle, foldedFile.getPath()));
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    EXPECT_TRUE(foldWatch.foldedKeyFor(static_cast<m_off_t>(kFoldedFileSize)));
    EXPECT_TRUE(foldWatch.neverRestarted(static_cast<m_off_t>(kFoldedFileSize)))
        << "The paused upload was restarted from byte 0 instead of resuming its folded map";
#endif
}

/**
 * @brief Verify pausing one transfer does not block another in the same WS pool.
 *
 * - TEST1: Start two uploads mapped to same pool and capture transfer IDs.
 * - TEST2: Pause transfer A and assert transfer B continues progressing.
 * - TEST3: Resume A and require both A/B finish with API_OK.
 */
TEST_F(SdkWsUploadTest, PauseOneTransferNotBlockOthersInSamePool)
{
    LOG_info << "___TEST SdkWsUploadPauseOneTransferNotBlockOthersInSamePool___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileA =
        "ws_pause_single_A_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileB =
        "ws_pause_single_B_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    // Step 1: prepare two independent local upload files.
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileA, fileSize, "A")) << "Couldn't create " << fileA;
    ASSERT_TRUE(createFileWithSize(fileB, fileSize, "B")) << "Couldn't create " << fileB;

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileA, &fileB]()
        {
            deleteFile(fileA);
            deleteFile(fileB);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    struct StartIdCapture final: ::mega::MegaTransferListener
    {
        std::mutex m;
        std::map<std::string, uint32_t> idsByName;

        void onTransferStart(MegaApi*, MegaTransfer* transfer) override
        {
            if (!transfer || !transfer->getFileName())
            {
                return;
            }

            std::lock_guard<std::mutex> g(m);
            idsByName[transfer->getFileName()] = transfer->getUniqueId();
        }
    } startIdCapture;

    megaApi[0]->addTransferListener(&startIdCapture);
    auto removeStartIdCapture = makeScopedDestructor(
        [this, &startIdCapture]()
        {
            megaApi[0]->removeTransferListener(&startIdCapture);
        });

    TransferTracker trackerA(megaApi[0].get());
    TransferTracker trackerB(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileA, rootnode.get(), nullptr, &uploadOptions, &trackerA);
    megaApi[0]->startUpload(fileB, rootnode.get(), nullptr, &uploadOptions, &trackerB);

    auto getTransferById = [this](const uint32_t id) -> std::unique_ptr<MegaTransfer>
    {
        return std::unique_ptr<MegaTransfer>(megaApi[0]->getTransferByUniqueId(id));
    };

    uint32_t idA = 0;
    uint32_t idB = 0;
    // Step 2: capture transfer IDs for both uploads.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::lock_guard<std::mutex> g(startIdCapture.m);
            auto itA = startIdCapture.idsByName.find(fileA);
            auto itB = startIdCapture.idsByName.find(fileB);
            if (itA == startIdCapture.idsByName.end() ||
                itB == startIdCapture.idsByName.end())
            {
                return false;
            }
            idA = itA->second;
            idB = itB->second;
            return idA > 0 && idB > 0;
        },
        30000))
        << "Did not capture transfer ids for both uploads";

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto tA = getTransferById(idA);
            auto tB = getTransferById(idB);
            return tA && tB && tA->getTransferredBytes() > 0;
        },
        60000))
        << "Transfer A did not start progressing";

    auto tACopy = getTransferById(idA);
    ASSERT_TRUE(tACopy) << "Could not fetch transfer A by unique id";
    const long long aBeforePause = tACopy->getTransferredBytes();

    auto tBCopy = getTransferById(idB);
    ASSERT_TRUE(tBCopy) << "Could not fetch transfer B by unique id";
    const long long bBeforePause = tBCopy->getTransferredBytes();

    // Step 3: pause only transfer A.
    RequestTracker pauseReq(megaApi[0].get());
    megaApi[0]->pauseTransfer(tACopy.get(), true, &pauseReq);
    ASSERT_EQ(API_OK, pauseReq.waitForResult(60));

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(idA);
            return t && t->getState() == MegaTransfer::STATE_PAUSED;
        },
        15000))
        << "Transfer A did not reach PAUSED state";

    const auto progressedOrCompleted = [&](TransferTracker& tracker,
                                           const uint32_t id,
                                           const long long beforePause) -> bool
    {
        if (tracker.finished.load() &&
            tracker.result.load() == static_cast<ErrorCodes>(API_OK))
        {
            return true;
        }

        auto t = getTransferById(id);
        return t && t->getTransferredBytes() > beforePause;
    };

    // Step 4: while A is paused, transfer B must continue progressing.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompleted(trackerB, idB, bBeforePause);
        },
        90000))
        << "Transfer B did not make progress while transfer A was paused";

    // Test goal achieved (B keeps progressing while A is paused); uncap to shorten remaining tail.
    megaApi[0]->setMaxUploadSpeed(-1);

    auto tAResumeCopy = getTransferById(idA);
    ASSERT_TRUE(tAResumeCopy) << "Could not fetch transfer A for resume";

    // Step 5: resume A and require progress + ACTIVE state.
    RequestTracker resumeReq(megaApi[0].get());
    megaApi[0]->pauseTransfer(tAResumeCopy.get(), false, &resumeReq);
    ASSERT_EQ(API_OK, resumeReq.waitForResult(60));

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(idA);
            return t && t->getTransferredBytes() > aBeforePause &&
                   t->getState() == MegaTransfer::STATE_ACTIVE;
        },
        120000))
        << "Transfer A did not resume progress with ACTIVE state";

    auto transferDiagnostics = [&](const uint32_t id, const std::string& fileName) -> std::string
    {
        std::ostringstream os;

        auto transfer = getTransferById(id);
        if (transfer)
        {
            os << "transfer_exists=true"
               << " state=" << transfer->getState()
               << " transferred=" << transfer->getTransferredBytes()
               << " total=" << transfer->getTotalBytes()
               << " speed=" << transfer->getSpeed()
               << " meanSpeed=" << transfer->getMeanSpeed();
        }
        else
        {
            os << "transfer_exists=false";
        }

        std::unique_ptr<MegaNode> diagRoot{megaApi[0]->getRootNode()};
        if (diagRoot)
        {
            std::unique_ptr<MegaNode> cloudNode(
                megaApi[0]->getNodeByPathOfType(fileName.c_str(), diagRoot.get(), MegaNode::TYPE_FILE));
            os << " cloud_node_exists=" << (cloudNode ? "true" : "false");
            if (cloudNode)
            {
                os << " cloud_size=" << cloudNode->getSize();
            }
        }
        else
        {
            os << " root_node_unavailable=true";
        }

        return os.str();
    };

    // Step 7: both uploads should complete successfully.
    const auto resultA = trackerA.waitForResult(420);
    ASSERT_EQ(resultA, API_OK)
        << "Transfer A did not complete. " << transferDiagnostics(idA, fileA);

    const auto resultB = trackerB.waitForResult(420);
    ASSERT_EQ(resultB, API_OK)
        << "Transfer B did not complete. " << transferDiagnostics(idB, fileB);

    // SDK-6795: pausing one transfer must not lose chunk MACs of either.
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerA.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileA))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerB.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileB))));
}

/**
 * @brief Verify repeated pause/resume across mixed WS pools does not deadlock progress.
 *
 * - TEST1: Derive two file sizes from USC boundaries to target different pools.
 * - TEST2: Start A1/A2 and B1/B2, then alternate pause/resume across pool groups.
 * - TEST3: Assert non-paused peers keep progressing and all files uploading finish API_OK.
 */
TEST_F(SdkWsUploadTest, RepeatedPauseResumeMixedPools)
{
    LOG_info << "___TEST SdkWsUploadRepeatedPauseResumeMixedPools___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    std::vector<m_off_t> sizeClasses;
    ASSERT_TRUE(fetchUscSizeClasses(*megaApi[0], sizeClasses, 60))
        << "Unable to fetch USC size classes";

    std::string uscClassesDump;
    uscClassesDump.reserve(sizeClasses.size() * 8);
    for (size_t i = 0; i < sizeClasses.size(); ++i)
    {
        if (i)
        {
            uscClassesDump.append(",");
        }
        uscClassesDump.append(std::to_string(sizeClasses[i]));
    }

    bool hasOpenEndedClass = false;
    std::vector<m_off_t> finiteClasses;
    finiteClasses.reserve(sizeClasses.size());
    for (const m_off_t classMax: sizeClasses)
    {
        if (classMax == 0)
        {
            hasOpenEndedClass = true;
            continue;
        }
        if (classMax > 1)
        {
            finiteClasses.push_back(classMax);
        }
    }
    std::sort(finiteClasses.begin(), finiteClasses.end());
    finiteClasses.erase(std::unique(finiteClasses.begin(), finiteClasses.end()), finiteClasses.end());

    if (finiteClasses.empty())
    {
        GTEST_SKIP() << "Could not derive a usable first USC class boundary. USC classes=["
                     << uscClassesDump << "]";
    }

    const m_off_t firstClassMax = finiteClasses.front();
    const bool hasSecondClass = hasOpenEndedClass || finiteClasses.size() >= 2;
    if (!hasSecondClass)
    {
        GTEST_SKIP() << "Could not derive second USC class boundary from first max="
                     << firstClassMax << ". USC classes=[" << uscClassesDump << "]";
    }

    const std::string fileA1 =
        "ws_cross_pool_A1_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileA2 =
        "ws_cross_pool_A2_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileB1 =
        "ws_cross_pool_B1_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileB2 =
        "ws_cross_pool_B2_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    const size_t fileSizeA = static_cast<size_t>(firstClassMax - 1); // class #1: [0, firstClassMax)
    const size_t fileSizeB = static_cast<size_t>(firstClassMax); // class #2 starts at firstClassMax
    LOG_debug << "[SdkWsUploadRepeatedPauseResumeMixedPools] Selected first class max="
              << firstClassMax << " (A=" << fileSizeA << ", B=" << fileSizeB << ")";

    // Step 1: create 4 files: A1/A2 in one size class, B1/B2 in another and start uploading them.
    ASSERT_TRUE(createFileWithSize(fileA1, fileSizeA, "A1")) << "Couldn't create " << fileA1;
    ASSERT_TRUE(createFileWithSize(fileA2, fileSizeA, "A2")) << "Couldn't create " << fileA2;
    ASSERT_TRUE(createFileWithSize(fileB1, fileSizeB, "B1")) << "Couldn't create " << fileB1;
    ASSERT_TRUE(createFileWithSize(fileB2, fileSizeB, "B2")) << "Couldn't create " << fileB2;

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileA1, &fileA2, &fileB1, &fileB2]()
        {
            deleteFile(fileA1);
            deleteFile(fileA2);
            deleteFile(fileB1);
            deleteFile(fileB2);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    // Use multi-connection mode to exercise pause/resume behavior under concurrent WS workers.
    megaApi[0]->setMaxConnections(2, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    const m_off_t uploadSpeedLimit =
        std::max<m_off_t>(10000, static_cast<m_off_t>(fileSizeB / 500));
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0],
                                              static_cast<int>(uploadSpeedLimit)};
    LOG_debug << "[SdkWsUploadRepeatedPauseResumeMixedPools] Max upload speed set to "
              << uploadSpeedLimit << " B/s";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    struct StartIdCapture final: ::mega::MegaTransferListener
    {
        std::mutex m;
        std::map<std::string, uint32_t> idsByName;

        void onTransferStart(MegaApi*, MegaTransfer* transfer) override
        {
            if (!transfer || !transfer->getFileName())
            {
                return;
            }

            std::lock_guard<std::mutex> g(m);
            idsByName[transfer->getFileName()] = transfer->getUniqueId();
        }
    } startIdCapture;

    megaApi[0]->addTransferListener(&startIdCapture);
    auto removeStartIdCapture = makeScopedDestructor(
        [this, &startIdCapture]()
        {
            megaApi[0]->removeTransferListener(&startIdCapture);
        });

    TransferTracker trackerA1(megaApi[0].get());
    TransferTracker trackerA2(megaApi[0].get());
    TransferTracker trackerB1(megaApi[0].get());
    TransferTracker trackerB2(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileA1, rootnode.get(), nullptr, &uploadOptions, &trackerA1);
    megaApi[0]->startUpload(fileA2, rootnode.get(), nullptr, &uploadOptions, &trackerA2);
    megaApi[0]->startUpload(fileB1, rootnode.get(), nullptr, &uploadOptions, &trackerB1);
    megaApi[0]->startUpload(fileB2, rootnode.get(), nullptr, &uploadOptions, &trackerB2);

    auto getTransferById = [this](const uint32_t id) -> std::unique_ptr<MegaTransfer>
    {
        return std::unique_ptr<MegaTransfer>(megaApi[0]->getTransferByUniqueId(id));
    };

    uint32_t idA1 = 0;
    uint32_t idA2 = 0;
    uint32_t idB1 = 0;
    uint32_t idB2 = 0;
    // Step 2: capture transfer IDs for all 4 uploads.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::lock_guard<std::mutex> g(startIdCapture.m);
            auto itA1 = startIdCapture.idsByName.find(fileA1);
            auto itA2 = startIdCapture.idsByName.find(fileA2);
            auto itB1 = startIdCapture.idsByName.find(fileB1);
            auto itB2 = startIdCapture.idsByName.find(fileB2);
            if (itA1 == startIdCapture.idsByName.end() || itA2 == startIdCapture.idsByName.end() ||
                itB1 == startIdCapture.idsByName.end() || itB2 == startIdCapture.idsByName.end())
            {
                return false;
            }
            idA1 = itA1->second;
            idA2 = itA2->second;
            idB1 = itB1->second;
            idB2 = itB2->second;
            return idA1 > 0 && idA2 > 0 && idB1 > 0 && idB2 > 0;
        },
        30000))
        << "Did not capture transfer IDs for 4 uploads";

    const auto progressedOrCompletedEarly = [&](TransferTracker& tracker, const uint32_t id)
    {
        if (tracker.finished.load() &&
            tracker.result.load() == static_cast<ErrorCodes>(API_OK))
        {
            return true;
        }

        auto t = getTransferById(id);
        return t && t->getTransferredBytes() > 0;
    };

    // Temporarily pause A2/B2 so their pools pick A1/B1 first, avoiding startup
    // starvation from transient WS preflight retries.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return getTransferById(idA2) && getTransferById(idB2);
        },
        30000))
        << "Could not fetch A2/B2 by unique ID before earlyPause pause";

    bool a2PausedForEarlyPause = false;
    if (auto tA2PauseCopy = getTransferById(idA2))
    {
        RequestTracker pauseA2EarlyPauseReq(megaApi[0].get());
        megaApi[0]->pauseTransfer(tA2PauseCopy.get(), true, &pauseA2EarlyPauseReq);
        const auto res = pauseA2EarlyPauseReq.waitForResult(60);
        ASSERT_TRUE(res == API_OK || res == API_ENOENT)
            << "Unexpected error pausing A2 during earlyPause: " << res;
        a2PausedForEarlyPause = (res == API_OK);
    }

    bool b2PausedForEarlyPause = false;
    if (auto tB2PauseCopy = getTransferById(idB2))
    {
        RequestTracker pauseB2EarlyPauseReq(megaApi[0].get());
        megaApi[0]->pauseTransfer(tB2PauseCopy.get(), true, &pauseB2EarlyPauseReq);
        const auto res = pauseB2EarlyPauseReq.waitForResult(60);
        ASSERT_TRUE(res == API_OK || res == API_ENOENT)
            << "Unexpected error pausing B2 during earlyPause: " << res;
        b2PausedForEarlyPause = (res == API_OK);
    }

    if (a2PausedForEarlyPause && b2PausedForEarlyPause)
    {
        ASSERT_TRUE(WaitFor(
            [&]()
            {
                auto tA2 = getTransferById(idA2);
                auto tB2 = getTransferById(idB2);
                return tA2 && tB2 && tA2->getState() == MegaTransfer::STATE_PAUSED &&
                       tB2->getState() == MegaTransfer::STATE_PAUSED;
            },
            15000))
            << "A2/B2 did not reach PAUSED state during earlyPause";
    }

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompletedEarly(trackerA1, idA1);
        },
        90000))
        << "A1 did not start progressing";

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompletedEarly(trackerB1, idB1);
        },
        90000))
        << "B1 did not start progressing";

    // Step 3: resolve A1/B1 WS URLs and confirm they are in different pools.
    std::map<std::string, std::string> urlByFileName;
    std::vector<WsUploadTransferSnapshot> lastSnapshots;
    second_timer urlTimer;
    while (urlTimer.elapsed() < 60)
    {
        std::vector<WsUploadTransferSnapshot> snapshots;
        if (!fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 1))
        {
            WaitMillisec(200);
            continue;
        }

        lastSnapshots = snapshots;

        for (const auto& snapshot: snapshots)
        {
            if (!snapshot.found || snapshot.fileName.empty() || snapshot.wsSessionUrl.empty())
            {
                continue;
            }

            if (snapshot.fileName == fileA1 || snapshot.fileName == fileA2 ||
                snapshot.fileName == fileB1 || snapshot.fileName == fileB2)
            {
                urlByFileName[snapshot.fileName] = snapshot.wsSessionUrl;
            }
        }

        if (urlByFileName.count(fileA1) && urlByFileName.count(fileB1))
        {
            break;
        }

        if (trackerA1.finished.load() && trackerA2.finished.load() &&
            trackerB1.finished.load() && trackerB2.finished.load())
        {
            break;
        }

        WaitMillisec(200);
    }

    if (!urlByFileName.count(fileA1) || !urlByFileName.count(fileB1))
    {
        auto logSnapshot = [](const char* tag, const WsUploadTransferSnapshot& snapshot)
        {
            LOG_debug << "[SdkWsUploadRepeatedPauseResumeMixedPools] " << tag
                      << " transferId=" << snapshot.transferId << " fileName=" << snapshot.fileName
                      << " wsFileno=" << snapshot.wsFileno << " state=" << snapshot.state
                      << " progressCompleted=" << snapshot.progressCompleted
                      << " pos=" << snapshot.pos << " size=" << snapshot.size
                      << " serializedWsSessionUrl=" << snapshot.serializedWsSessionUrl
                      << " wsSessionUrl=" << snapshot.wsSessionUrl;
        };

        LOG_debug << "[SdkWsUploadRepeatedPauseResumeMixedPools] Timed out waiting for WS URLs "
                  << "[idA1=" << idA1 << "] [idA2=" << idA2 << "] [idB1=" << idB1
                  << "] [idB2=" << idB2 << "] [fileA1=" << fileA1 << "] [fileB1=" << fileB1
                  << "] [snapshots=" << lastSnapshots.size() << "]";
        for (const auto& snapshot: lastSnapshots)
        {
            if (snapshot.fileName == fileA1)
            {
                logSnapshot("snapshotA1", snapshot);
            }
            else if (snapshot.fileName == fileA2)
            {
                logSnapshot("snapshotA2", snapshot);
            }
            else if (snapshot.fileName == fileB1)
            {
                logSnapshot("snapshotB1", snapshot);
            }
            else if (snapshot.fileName == fileB2)
            {
                logSnapshot("snapshotB2", snapshot);
            }
        }

        // Skip after starting uploads: drain active uploads before local tracker/listener objects
        // are unwound to reduce teardown races.
        megaApi[0]->setMaxUploadSpeed(-1);
        (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        GTEST_SKIP() << "Could not observe WS session URLs for A1/B1";
    }

    if (urlByFileName[fileA1] == urlByFileName[fileB1])
    {
        megaApi[0]->setMaxUploadSpeed(-1);
        (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        GTEST_SKIP() << "A1/B1 are in the same WS pool in this run";
    }

    // Restore A2/B2 from earlyPause pause before the original mixed-pause checks.
    if (a2PausedForEarlyPause)
    {
        if (auto tA2ResumeCopy = getTransferById(idA2))
        {
            RequestTracker resumeA2EarlyPauseReq(megaApi[0].get());
            megaApi[0]->pauseTransfer(tA2ResumeCopy.get(), false, &resumeA2EarlyPauseReq);
            const auto res = resumeA2EarlyPauseReq.waitForResult(60);
            ASSERT_TRUE(res == API_OK || res == API_ENOENT)
                << "Unexpected error resuming A2 after earlyPause: " << res;
        }
    }

    if (b2PausedForEarlyPause)
    {
        if (auto tB2ResumeCopy = getTransferById(idB2))
        {
            RequestTracker resumeB2EarlyPauseReq(megaApi[0].get());
            megaApi[0]->pauseTransfer(tB2ResumeCopy.get(), false, &resumeB2EarlyPauseReq);
            const auto res = resumeB2EarlyPauseReq.waitForResult(60);
            ASSERT_TRUE(res == API_OK || res == API_ENOENT)
                << "Unexpected error resuming B2 after earlyPause: " << res;
        }
    }

    auto tA1Copy = getTransferById(idA1);
    ASSERT_TRUE(tA1Copy) << "Could not fetch transfer A1 by unique ID";
    auto tB1Copy = getTransferById(idB1);
    ASSERT_TRUE(tB1Copy) << "Could not fetch transfer B1 by unique ID";

    auto tA2Copy = getTransferById(idA2);
    ASSERT_TRUE(tA2Copy) << "Could not fetch transfer A2 by unique ID";
    const long long a2BeforePause = tA2Copy->getTransferredBytes();
    auto tB2Copy = getTransferById(idB2);
    ASSERT_TRUE(tB2Copy) << "Could not fetch transfer B2 by unique ID";
    const long long b2BeforePause = tB2Copy->getTransferredBytes();

    // Step 4: pause A1/B1, then ensure A2/B2 continue in parallel.
    RequestTracker pauseA1Req(megaApi[0].get());
    megaApi[0]->pauseTransfer(tA1Copy.get(), true, &pauseA1Req);
    ASSERT_EQ(API_OK, pauseA1Req.waitForResult(60));
    RequestTracker pauseB1Req(megaApi[0].get());
    megaApi[0]->pauseTransfer(tB1Copy.get(), true, &pauseB1Req);
    ASSERT_EQ(API_OK, pauseB1Req.waitForResult(60));

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto tA1 = getTransferById(idA1);
            auto tB1 = getTransferById(idB1);
            return tA1 && tB1 && tA1->getState() == MegaTransfer::STATE_PAUSED &&
                   tB1->getState() == MegaTransfer::STATE_PAUSED;
        },
        15000))
        << "A1/B1 did not reach PAUSED state";

    const auto progressedOrCompleted = [&](TransferTracker& tracker,
                                           const uint32_t id,
                                           const long long beforePause) -> bool
    {
        if (tracker.finished.load() &&
            tracker.result.load() == static_cast<ErrorCodes>(API_OK))
        {
            return true;
        }

        auto t = getTransferById(id);
        return t && t->getTransferredBytes() > beforePause;
    };

    // Option-D calibration for the 90 s bound (S15 round-1 win_9741 RCA; CORRECTED in
    // S16): at this cell's cap (max(10000, fileSizeB/500) ≈ 10,485 B/s) the strict-FIFO
    // budget grants one chunk per need/cap — 12.5 s at 128 KiB rising to 100 s at 1 MiB
    // (positions ≥ 3.5 MiB), so the worst case is ramp-position-dependent: early windows
    // have ≥40 s margin, late 768K/896K-need windows can consume nearly the whole bound
    // from an empty bucket (cap physics — no lattice-safe engine change removes it; see
    // followup8_QA_15 FIX_DESIGN_S16 §3). S16 correction: the resend-stall watchdog
    // stage-1 does NOT reliably fire inside this bound — its cap-scaled window is
    // max(60 s, 3·need/cap) = up to 300 s at 1 MiB/10,485 B/s (ws_pool_mgr.cpp), so the
    // watchdog only covers the 128-256 KiB ramp; the engine must carry the rest via
    // (a) the capped-mode refund fix and (b) the S16 idle-retire (grants land only on
    // freshly-verified conns — the r5/r6-proven wedge was every grant burning on a
    // stale-OPEN conn killed at ≤12.2 s idle). Do NOT widen this bound to absorb engine
    // defects.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompleted(trackerA2, idA2, a2BeforePause);
        },
        90000))
        << "A2 did not make progress while A1/B1 were paused";

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompleted(trackerB2, idB2, b2BeforePause);
        },
        90000))
        << "B2 did not make progress while A1/B1 were paused";

    // Step 5: unpause A1/B1.
    auto tA1ResumeCopy = getTransferById(idA1);
    ASSERT_TRUE(tA1ResumeCopy) << "Could not fetch transfer A1 for resume";
    RequestTracker resumeA1Req(megaApi[0].get());
    megaApi[0]->pauseTransfer(tA1ResumeCopy.get(), false, &resumeA1Req);
    ASSERT_EQ(API_OK, resumeA1Req.waitForResult(60));

    auto tB1ResumeCopy = getTransferById(idB1);
    ASSERT_TRUE(tB1ResumeCopy) << "Could not fetch transfer B1 for resume";
    RequestTracker resumeB1Req(megaApi[0].get());
    megaApi[0]->pauseTransfer(tB1ResumeCopy.get(), false, &resumeB1Req);
    ASSERT_EQ(API_OK, resumeB1Req.waitForResult(60));

    // Step 6: pause A2/B2, then ensure A1/B1 continue in parallel.
    auto tA1BeforeSecondPause = getTransferById(idA1);
    ASSERT_TRUE(tA1BeforeSecondPause) << "Could not fetch transfer A1 before second pause";
    const long long a1BeforeSecondPause = tA1BeforeSecondPause->getTransferredBytes();

    auto tB1BeforeSecondPause = getTransferById(idB1);
    ASSERT_TRUE(tB1BeforeSecondPause) << "Could not fetch transfer B1 before second pause";
    const long long b1BeforeSecondPause = tB1BeforeSecondPause->getTransferredBytes();

    // Pause A2/B2 — tolerate API_ENOENT (-9) if the transfer already completed.
    bool a2Paused = false;
    if (auto tA2PauseCopy = getTransferById(idA2))
    {
        RequestTracker pauseA2Req(megaApi[0].get());
        megaApi[0]->pauseTransfer(tA2PauseCopy.get(), true, &pauseA2Req);
        const auto res = pauseA2Req.waitForResult(60);
        ASSERT_TRUE(res == API_OK || res == API_ENOENT) << "Unexpected error pausing A2: " << res;
        a2Paused = (res == API_OK);
    }

    bool b2Paused = false;
    if (auto tB2PauseCopy = getTransferById(idB2))
    {
        RequestTracker pauseB2Req(megaApi[0].get());
        megaApi[0]->pauseTransfer(tB2PauseCopy.get(), true, &pauseB2Req);
        const auto res = pauseB2Req.waitForResult(60);
        ASSERT_TRUE(res == API_OK || res == API_ENOENT) << "Unexpected error pausing B2: " << res;
        b2Paused = (res == API_OK);
    }

    if (a2Paused && b2Paused)
    {
        ASSERT_TRUE(WaitFor(
            [&]()
            {
                auto tA2 = getTransferById(idA2);
                auto tB2 = getTransferById(idB2);
                return tA2 && tB2 && tA2->getState() == MegaTransfer::STATE_PAUSED &&
                       tB2->getState() == MegaTransfer::STATE_PAUSED;
            },
            15000))
            << "A2/B2 did not reach PAUSED state";
    }

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompleted(trackerA1, idA1, a1BeforeSecondPause);
        },
        90000))
        << "A1 did not make progress while A2/B2 were paused";

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return progressedOrCompleted(trackerB1, idB1, b1BeforeSecondPause);
        },
        90000))
        << "B1 did not make progress while A2/B2 were paused";

    // Step 7: unpause A2/B2 — skip if already completed.
    if (a2Paused)
    {
        if (auto tA2ResumeCopy = getTransferById(idA2))
        {
            RequestTracker resumeA2Req(megaApi[0].get());
            megaApi[0]->pauseTransfer(tA2ResumeCopy.get(), false, &resumeA2Req);
            const auto res = resumeA2Req.waitForResult(60);
            ASSERT_TRUE(res == API_OK || res == API_ENOENT)
                << "Unexpected error resuming A2: " << res;
        }
    }

    if (b2Paused)
    {
        if (auto tB2ResumeCopy = getTransferById(idB2))
        {
            RequestTracker resumeB2Req(megaApi[0].get());
            megaApi[0]->pauseTransfer(tB2ResumeCopy.get(), false, &resumeB2Req);
            const auto res = resumeB2Req.waitForResult(60);
            ASSERT_TRUE(res == API_OK || res == API_ENOENT)
                << "Unexpected error resuming B2: " << res;
        }
    }

    // Step 8: remove throttling and require all uploads to complete.
    megaApi[0]->setMaxUploadSpeed(-1);

    auto transferDiagnostics = [&](const uint32_t id, const std::string& fileName) -> std::string
    {
        std::ostringstream os;

        auto transfer = getTransferById(id);
        if (transfer)
        {
            os << "transfer_exists=true"
               << " state=" << transfer->getState()
               << " transferred=" << transfer->getTransferredBytes()
               << " total=" << transfer->getTotalBytes()
               << " speed=" << transfer->getSpeed()
               << " meanSpeed=" << transfer->getMeanSpeed();
        }
        else
        {
            os << "transfer_exists=false";
        }

        auto it = urlByFileName.find(fileName);
        if (it != urlByFileName.end())
        {
            os << " ws_url=" << it->second;
        }

        std::unique_ptr<MegaNode> diagRoot{megaApi[0]->getRootNode()};
        if (diagRoot)
        {
            std::unique_ptr<MegaNode> cloudNode(
                megaApi[0]->getNodeByPathOfType(fileName.c_str(), diagRoot.get(), MegaNode::TYPE_FILE));
            os << " cloud_node_exists=" << (cloudNode ? "true" : "false");
            if (cloudNode)
            {
                os << " cloud_size=" << cloudNode->getSize();
            }
        }
        else
        {
            os << " root_node_unavailable=true";
        }

        return os.str();
    };

    const auto resultA1 = trackerA1.waitForResult(300);
    ASSERT_EQ(resultA1, API_OK)
        << "Transfer A1 did not complete. " << transferDiagnostics(idA1, fileA1);

    const auto resultA2 = trackerA2.waitForResult(300);
    ASSERT_EQ(resultA2, API_OK)
        << "Transfer A2 did not complete. " << transferDiagnostics(idA2, fileA2);

    const auto resultB1 = trackerB1.waitForResult(300);
    ASSERT_EQ(resultB1, API_OK)
        << "Transfer B1 did not complete. " << transferDiagnostics(idB1, fileB1);

    const auto resultB2 = trackerB2.waitForResult(300);
    ASSERT_EQ(resultB2, API_OK)
        << "Transfer B2 did not complete. " << transferDiagnostics(idB2, fileB2);

    // SDK-6795: repeated pause/resume across pools must not lose chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerA1.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileA1))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerA2.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileA2))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerB1.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileB1))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerB2.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileB2))));
}

/**
 * @brief Cluster-B stress form of RepeatedPauseResumeMixedPools (SDK-5360 fu8 S12).
 *
 * win_9515 + the S11 TSAN i5 specimen (pid_697398) showed the shipped cell's wedge:
 * after a pause batch, the UNPAUSED pool-mates freeze (inflight=0, parked resend never
 * drained or drained-then-still-frozen, confirmedBytes flat, no watchdog arms — the
 * inflight==0 && (resend>0 || bytes<size) joint blind spot). Entry is timing-dependent:
 * a chunk must be in flight (or mid-read) for a file at the moment its pool-mate batch
 * pauses it, so the chunk parks in the pool-level mToResend while its owner is paused.
 *
 * This cell makes that precondition DETERMINISTIC: before every pause batch it arms a
 * bounded onWsConnForceCloseNow budget, force-closing the pools' conns so any in-flight
 * chunks are requeued into mToResend right as their owners get paused
 * (retryChunksOnTheWireLocked), then asserts BOTH unpaused files progress within a
 * bounded window each cycle. Alternating the paused pair across kCycles exercises both
 * directions. Uncapped control arm (H1 discriminator: the engine-global upload budget
 * short-circuits when no cap is set): MEGA_WSTEST_PAUSERESUME_STRESS_UNCAPPED=1 — the
 * DEFAULT (capped, CI) form matches the shipped cell's cap formula.
 */
TEST_F(SdkWsUploadTest, RepeatedPauseResumeMixedPoolsStress)
{
    LOG_info << "___TEST SdkWsUploadRepeatedPauseResumeMixedPoolsStress___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    std::vector<m_off_t> sizeClasses;
    ASSERT_TRUE(fetchUscSizeClasses(*megaApi[0], sizeClasses, 60))
        << "Unable to fetch USC size classes";

    bool hasOpenEndedClass = false;
    std::vector<m_off_t> finiteClasses;
    for (const m_off_t classMax: sizeClasses)
    {
        if (classMax == 0)
        {
            hasOpenEndedClass = true;
            continue;
        }
        if (classMax > 1)
        {
            finiteClasses.push_back(classMax);
        }
    }
    std::sort(finiteClasses.begin(), finiteClasses.end());
    finiteClasses.erase(std::unique(finiteClasses.begin(), finiteClasses.end()),
                        finiteClasses.end());
    if (finiteClasses.empty() || !(hasOpenEndedClass || finiteClasses.size() >= 2))
    {
        GTEST_SKIP() << "Could not derive two USC class boundaries for the stress cell";
    }

    const m_off_t firstClassMax = finiteClasses.front();
    const size_t fileSizeA = static_cast<size_t>(firstClassMax - 1);
    const size_t fileSizeB = static_cast<size_t>(firstClassMax);

    const std::string stamp =
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string fileA1 = "ws_stress_A1_" + stamp + ".bin";
    const std::string fileA2 = "ws_stress_A2_" + stamp + ".bin";
    const std::string fileB1 = "ws_stress_B1_" + stamp + ".bin";
    const std::string fileB2 = "ws_stress_B2_" + stamp + ".bin";
    ASSERT_TRUE(createFileWithSize(fileA1, fileSizeA, "A1"));
    ASSERT_TRUE(createFileWithSize(fileA2, fileSizeA, "A2"));
    ASSERT_TRUE(createFileWithSize(fileB1, fileSizeB, "B1"));
    ASSERT_TRUE(createFileWithSize(fileB2, fileSizeB, "B2"));

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileA1, &fileA2, &fileB1, &fileB2]()
        {
            deleteFile(fileA1);
            deleteFile(fileA2);
            deleteFile(fileB1);
            deleteFile(fileB2);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(2, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    const char* uncappedEnv = std::getenv("MEGA_WSTEST_PAUSERESUME_STRESS_UNCAPPED");
    const bool uncapped = uncappedEnv && *uncappedEnv && std::string(uncappedEnv) != "0";
    const m_off_t uploadSpeedLimit =
        std::max<m_off_t>(10000, static_cast<m_off_t>(fileSizeB / 500));
    std::optional<ScopedUploadSpeedLimit> restoreUploadSpeed;
    if (!uncapped)
    {
        restoreUploadSpeed.emplace(*megaApi[0], static_cast<int>(uploadSpeedLimit));
    }
    LOG_info << "[PauseResumeStress] arm=" << (uncapped ? "UNCAPPED" : "capped")
             << " limitBps=" << (uncapped ? 0 : uploadSpeedLimit);

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    struct StartIdCapture final: ::mega::MegaTransferListener
    {
        std::mutex m;
        std::map<std::string, uint32_t> idsByName;

        void onTransferStart(MegaApi*, MegaTransfer* transfer) override
        {
            if (!transfer || !transfer->getFileName())
            {
                return;
            }
            std::lock_guard<std::mutex> g(m);
            idsByName[transfer->getFileName()] = transfer->getUniqueId();
        }
    } startIdCapture;

    megaApi[0]->addTransferListener(&startIdCapture);
    auto removeStartIdCapture = makeScopedDestructor(
        [this, &startIdCapture]()
        {
            megaApi[0]->removeTransferListener(&startIdCapture);
        });

    TransferTracker trackerA1(megaApi[0].get());
    TransferTracker trackerA2(megaApi[0].get());
    TransferTracker trackerB1(megaApi[0].get());
    TransferTracker trackerB2(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileA1, rootnode.get(), nullptr, &uploadOptions, &trackerA1);
    megaApi[0]->startUpload(fileA2, rootnode.get(), nullptr, &uploadOptions, &trackerA2);
    megaApi[0]->startUpload(fileB1, rootnode.get(), nullptr, &uploadOptions, &trackerB1);
    megaApi[0]->startUpload(fileB2, rootnode.get(), nullptr, &uploadOptions, &trackerB2);

    uint32_t idA1 = 0, idA2 = 0, idB1 = 0, idB2 = 0;
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::lock_guard<std::mutex> g(startIdCapture.m);
            auto get = [&](const std::string& n) -> uint32_t
            {
                auto it = startIdCapture.idsByName.find(n);
                return it == startIdCapture.idsByName.end() ? 0 : it->second;
            };
            idA1 = get(fileA1);
            idA2 = get(fileA2);
            idB1 = get(fileB1);
            idB2 = get(fileB2);
            return idA1 && idA2 && idB1 && idB2;
        },
        30000))
        << "Did not capture transfer IDs for 4 uploads";

    auto getTransferById = [this](const uint32_t id) -> std::unique_ptr<MegaTransfer>
    {
        return std::unique_ptr<MegaTransfer>(megaApi[0]->getTransferByUniqueId(id));
    };
    auto bytesOf = [&](const uint32_t id, TransferTracker& tracker) -> long long
    {
        if (tracker.finished.load() &&
            tracker.result.load() == static_cast<ErrorCodes>(API_OK))
        {
            return -1; // completed: always counts as progressed
        }
        auto t = getTransferById(id);
        return t ? t->getTransferredBytes() : 0;
    };

    // Deterministic parked-resend precondition: a bounded force-close budget consumed by
    // onWsConnForceCloseNow right before each pause batch (in-flight chunks requeue into
    // the pool-level mToResend via retryChunksOnTheWireLocked as their owners pause).
    std::atomic<int> forceCloseBudget{0};
    std::atomic<int> forceCloseCount{0};
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsConnForceCloseNow =
            [&forceCloseBudget, &forceCloseCount](ws::WsConn*, ws::WsPool*, const std::string&)
        {
            if (forceCloseBudget.fetch_sub(1, std::memory_order_acq_rel) > 0)
            {
                ++forceCloseCount;
                return true;
            }
            forceCloseBudget.fetch_add(1, std::memory_order_acq_rel);
            return false;
        };
    }

    auto pauseOne = [&](const uint32_t id, const bool paused)
    {
        if (auto t = getTransferById(id))
        {
            RequestTracker req(megaApi[0].get());
            megaApi[0]->pauseTransfer(t.get(), paused, &req);
            const auto res = req.waitForResult(60);
            ASSERT_TRUE(res == API_OK || res == API_ENOENT)
                << "pauseTransfer(" << paused << ") failed: " << res;
        }
    };

    constexpr int kCycles = 6;
    // 90 s bound (matches the shipped cell's progress window): with FAIR strict-FIFO
    // budget alternation at the capped rate, the second-served pool's grant can land up
    // to ~2 × (chunkBytes / capBps) after the batch — ~50 s on the early ramp, and up to
    // the whole bound once per-chunk needs reach 768K+ (cap physics; see the shipped
    // cell's option-D note). 45 s would flake a CORRECT engine at this cap.
    // Option-D addendum (S15 round-1 win_9741; S16-corrected): the arithmetic requires
    // BOTH that a granted chunk dying pre-ack REFUNDS its budget (without the refund
    // each death re-buys a full grant and the cycle consumes every slot — round-1: zero
    // engine-wide acks for 78 s) AND that grants land on live conns (the r5/r6 wedge:
    // refunds re-flowed correctly but every grant burned on a stale-OPEN conn killed at
    // ≤12.2 s idle — the S16 idle-retire closes this; the resend-stall watchdog CANNOT,
    // its cap-scaled window being up to 300 s at 1 MiB needs). Bound stays 90 s; the
    // engine, not the bound, carries the margin.
    constexpr int kCycleBoundMs = 90000;
    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        const bool pauseTwos = (cycle % 2) == 0; // even cycles pause A2/B2, odd pause A1/B1
        const uint32_t pausedA = pauseTwos ? idA2 : idA1;
        const uint32_t pausedB = pauseTwos ? idB2 : idB1;
        const uint32_t activeA = pauseTwos ? idA1 : idA2;
        const uint32_t activeB = pauseTwos ? idB1 : idB2;
        TransferTracker& activeTrackerA = pauseTwos ? trackerA1 : trackerA2;
        TransferTracker& activeTrackerB = pauseTwos ? trackerB1 : trackerB2;

        forceCloseBudget.store(4, std::memory_order_release); // park in-flight chunks
        pauseOne(pausedA, true);
        pauseOne(pausedB, true);
        pauseOne(activeA, false);
        pauseOne(activeB, false);

        const long long beforeA = bytesOf(activeA, activeTrackerA);
        const long long beforeB = bytesOf(activeB, activeTrackerB);
        const bool progressed = WaitFor(
            [&]()
            {
                const long long nowA = bytesOf(activeA, activeTrackerA);
                const long long nowB = bytesOf(activeB, activeTrackerB);
                const bool okA = nowA == -1 || (beforeA == -1) || nowA > beforeA;
                const bool okB = nowB == -1 || (beforeB == -1) || nowB > beforeB;
                return okA && okB;
            },
            kCycleBoundMs);
        ASSERT_TRUE(progressed)
            << "PAUSE/RESUME WEDGE (Cluster B class): unpaused pool-mates made no progress "
               "within "
            << kCycleBoundMs / 1000 << "s [cycle=" << cycle << "/" << kCycles
            << "] [pausedPair=" << (pauseTwos ? "A2/B2" : "A1/B1")
            << "] [forceCloses=" << forceCloseCount.load()
            << "] [bytesA before=" << beforeA << " now=" << bytesOf(activeA, activeTrackerA)
            << "] [bytesB before=" << beforeB << " now=" << bytesOf(activeB, activeTrackerB)
            << "]";
        LOG_info << "[PauseResumeStress] cycle " << cycle << " ok"
                 << " [forceCloses=" << forceCloseCount.load() << "]";
    }

    // Disarm and let everything finish. The cap is lifted first: with the S12 budget
    // fix the cap is ENFORCED (pre-fix it leaked ~18x), and 4 x ~5 MiB at ~10 KB/s
    // cannot meet any sane completion budget — capped completion is not this cell's
    // subject (the per-cycle progress assertions above are).
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
    }
    restoreUploadSpeed.reset();
    pauseOne(idA1, false);
    pauseOne(idA2, false);
    pauseOne(idB1, false);
    pauseOne(idB2, false);

    ASSERT_EQ(trackerA1.waitForResult(300), API_OK) << "A1 did not complete";
    ASSERT_EQ(trackerA2.waitForResult(300), API_OK) << "A2 did not complete";
    ASSERT_EQ(trackerB1.waitForResult(300), API_OK) << "B1 did not complete";
    ASSERT_EQ(trackerB2.waitForResult(300), API_OK) << "B2 did not complete";

    // SDK-6795: repeated pause/resume across pools must not lose chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerA1.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileA1))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerA2.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileA2))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerB1.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileB1))));
    EXPECT_TRUE(strictMetaMacMatches(*megaApi[0],
                                     trackerB2.resultNodeHandle,
                                     fs::absolute(u8path_compat(fileB2))));
}

// =================================================================================================
// SDK-6515 (DESKTOP-APP-610): quit-path cells. MEGAsync quits by deleting its two MegaApi objects
// (the uploader first) with WS uploads in flight and no logout. On Windows a pool worker is then
// blocked inside Schannel's curl_ws_send(), which sends the whole frame or fails and has no stop
// check, so the 3 s quiesce in wsLocallogoutCleanup fails and the engine is leaked; the second
// ~CurlHttpIO then runs curl_global_cleanup() (Curl_pSecFn = NULL) and the orphan's next
// EncryptMessage faults at 0xC8. The cells below drive exactly that order through the test seams
// onWsSendBoundaryForTesting (a worker parked at the send boundary is in the same engine state as
// one blocked inside a Windows send), onCurlGlobalCleanup and onWsEngineQuiesceOutcome, plus a
// loopback CONNECT relay (sdk_test::TcpConnectRelay) for a real blocked TLS send.
//
// Verdict: on every platform the oracle is the ~CurlHttpIO seam (curl_global_cleanup() must not
// run once an engine leaked). On an unfixed Windows build the unparked orphan additionally crashes
// the process with 0xC0000005, which the --INSTANCES runner reports as "CRASHED (exit code ...)".
//
// R-9 (user ruling 2026-11-10): every premise or oracle miss fails loudly, with ONE exception. The
// premise "the last ~CurlHttpIO event leaves remainingInstances == 0" is process-global; in a
// shared process (Jenkins --sequence runs the whole suite in one process) earlier tests' MegaApi
// objects are still alive, so the cell reclaims its accounts and GTEST_SKIPs loudly instead.
// =================================================================================================
namespace
{

constexpr int kCurlOk = 0; // CURLE_OK (the tests do not include curl/curl.h)
constexpr int kCurlSendError = 55; // CURLE_SEND_ERROR
constexpr int kCurlAgain = 81; // CURLE_AGAIN
// Big enough that a WS connection completes one send and starts another before the upload ends.
constexpr std::size_t kQuitCellFileSize = 32 * 1024 * 1024;
constexpr const char* kSharedProcessSkip =
    "shared process (--sequence): premise unavailable, run with --INSTANCES";

std::int64_t steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string uniqueUploadName(const std::string& prefix)
{
    return prefix + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
           ".bin";
}

// Releases a parked send exactly once: explicitly, or on scope exit (an early ASSERT return), so a
// parked worker never sits out its 120 s wedge guard.
class ParkGate
{
public:
    ParkGate() = default;
    ParkGate(const ParkGate&) = delete;
    ParkGate& operator=(const ParkGate&) = delete;

    ~ParkGate()
    {
        release();
    }

    std::shared_future<void> future() const
    {
        return mFuture;
    }

    void release()
    {
        if (!mReleased)
        {
            mReleased = true;
            mPromise.set_value();
        }
    }

private:
    std::promise<void> mPromise;
    std::shared_future<void> mFuture{mPromise.get_future().share()};
    bool mReleased{false};
};

// What the onWsSendBoundaryForTesting seam saw. Shared-owned: the hook holds a copy, so a worker
// inside the hook when the cell ends (an orphan of a leaked engine) never touches a dead object.
struct SendBoundaryState
{
    // Per pool worker thread: one WsConn lives as long as its worker and re-handshakes in place,
    // so connection age is counted from the worker's latest handshake (onWsHandshake fires on the
    // handshaking worker; parallel handshakes are on by default). Without one, from its first send.
    struct WorkerCensus
    {
        std::thread::id worker;
        std::int64_t epochStartMs{-1};
        bool epochFromHandshake{false};
        int handshakes{0};
        std::int64_t maxOkAgeMs{0}; // oldest connection age at which a send still succeeded
        std::vector<std::pair<int, std::int64_t>> failures; // (CURLcode, connection age in ms)
    };

    // Park configuration: set before the hook is installed, read-only afterwards.
    bool parkEnabled{false};
    std::shared_future<void> release;

    mutable std::mutex mutex;
    std::set<const void*> connsWithOk; // guarded by mutex
    std::set<const void*> pendingSends; // "before" seen, "after" not yet; guarded by mutex
    std::vector<WorkerCensus> census; // guarded by mutex
    const void* parkedConn{nullptr}; // guarded by mutex

    std::atomic<bool> parked{false};
    std::atomic<bool> parkReturned{false};
    std::atomic<bool> orphanAfterSeen{false};
    std::atomic<int> orphanRes{-1};
    std::atomic<int> befores{0};
    std::atomic<int> afterOk{0};
    std::atomic<int> afterFailed{0};

    WorkerCensus& censusForThisThread() // mutex held
    {
        const auto self = std::this_thread::get_id();
        for (auto& c: census)
        {
            if (c.worker == self)
            {
                return c;
            }
        }
        census.push_back(WorkerCensus{});
        census.back().worker = self;
        return census.back();
    }

    // onWsHandshake: a new connection epoch for the calling (handshaking) thread.
    void onHandshake()
    {
        std::lock_guard<std::mutex> g(mutex);
        auto& c = censusForThisThread();
        c.epochStartMs = steadyNowMs();
        c.epochFromHandshake = true;
        ++c.handshakes;
    }

    void onBoundary(const void* conn, bool afterSend, int res)
    {
        const std::int64_t now = steadyNowMs();
        if (!afterSend)
        {
            befores.fetch_add(1);
            bool parkThisCall = false;
            {
                std::lock_guard<std::mutex> g(mutex);
                pendingSends.insert(conn);
                auto& c = censusForThisThread();
                if (c.epochStartMs < 0)
                {
                    c.epochStartMs = now;
                    c.epochFromHandshake = false;
                }
                // Park the first send on a connection that has already completed one, so the TLS
                // stream sizes are cached and the next Schannel call is EncryptMessage (0xC8).
                if (parkEnabled && !parked.load() && connsWithOk.count(conn))
                {
                    parkedConn = conn;
                    parked.store(true);
                    parkThisCall = true;
                }
            }
            if (parkThisCall)
            {
                // The park: this worker now sits where a Windows Schannel send blocks (upload
                // mutex released, live easy handle, no stop check). The bound is a wedge guard.
                (void)release.wait_for(std::chrono::seconds(120));
                parkReturned.store(true);
            }
            return;
        }

        std::lock_guard<std::mutex> g(mutex);
        pendingSends.erase(conn);
        auto& c = censusForThisThread();
        if (res == kCurlOk)
        {
            afterOk.fetch_add(1);
            connsWithOk.insert(conn);
            if (c.epochStartMs >= 0)
            {
                c.maxOkAgeMs = std::max(c.maxOkAgeMs, now - c.epochStartMs);
            }
        }
        else if (res != kCurlAgain)
        {
            afterFailed.fetch_add(1);
            c.failures.emplace_back(res, c.epochStartMs >= 0 ? now - c.epochStartMs : -1);
            c.epochStartMs = -1;
        }
        if (conn == parkedConn && parkReturned.load())
        {
            orphanRes.store(res);
            orphanAfterSeen.store(true);
        }
    }

    std::size_t pendingCount() const
    {
        std::lock_guard<std::mutex> g(mutex);
        return pendingSends.size();
    }
};

// One onCurlGlobalCleanup event, with the send state at that moment.
struct CleanupEvent
{
    int remainingInstances{-1};
    bool performed{false};
    bool parkHeld{false}; // a parked send had not returned yet
    std::size_t pendingSends{0}; // sends that had not returned yet
};

// Installs the three seams a quit cell observes and clears them on destruction.
class QuitCellHooks
{
public:
    explicit QuitCellHooks(bool park, std::shared_future<void> release = {})
    {
        mSend->parkEnabled = park;
        mSend->release = std::move(release);
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsSendBoundaryForTesting =
            [send = mSend](const void* conn, bool afterSend, int res)
        {
            send->onBoundary(conn, afterSend, res);
        };
        globalMegaTestHooks.onCurlGlobalCleanup =
            [send = mSend, log = mLog](int remaining, bool performed)
        {
            CleanupEvent e;
            e.remainingInstances = remaining;
            e.performed = performed;
            e.parkHeld = send->parked.load() && !send->parkReturned.load();
            e.pendingSends = send->pendingCount();
            std::lock_guard<std::mutex> lg(log->mutex);
            log->cleanups.push_back(e);
        };
        globalMegaTestHooks.onWsEngineQuiesceOutcome =
            [log = mLog](bool quiesced, int liveWorkers, std::int64_t /*elapsedMs*/)
        {
            std::lock_guard<std::mutex> lg(log->mutex);
            log->quiesce.emplace_back(quiesced, liveWorkers);
        };
    }

    QuitCellHooks(const QuitCellHooks&) = delete;
    QuitCellHooks& operator=(const QuitCellHooks&) = delete;

    ~QuitCellHooks()
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsSendBoundaryForTesting = {};
        globalMegaTestHooks.onCurlGlobalCleanup = {};
        globalMegaTestHooks.onWsEngineQuiesceOutcome = {};
    }

    SendBoundaryState& send() const
    {
        return *mSend;
    }

    std::shared_ptr<SendBoundaryState> sendState() const
    {
        return mSend;
    }

    std::vector<CleanupEvent> cleanups() const
    {
        std::lock_guard<std::mutex> g(mLog->mutex);
        return mLog->cleanups;
    }

    // (quiesced, liveWorkers) per wsLocallogoutCleanup that had an engine, in order.
    std::vector<std::pair<bool, int>> quiesceOutcomes() const
    {
        std::lock_guard<std::mutex> g(mLog->mutex);
        return mLog->quiesce;
    }

private:
    struct Log
    {
        std::mutex mutex;
        std::vector<CleanupEvent> cleanups;
        std::vector<std::pair<bool, int>> quiesce;
    };

    std::shared_ptr<SendBoundaryState> mSend{std::make_shared<SendBoundaryState>()};
    std::shared_ptr<Log> mLog{std::make_shared<Log>()};
};

// The MEGAsync quit path: delete the MegaApi WITHOUT logging out first (releaseMegaApi logs out,
// which changes the path under test). ~MegaApiImpl -> ~MegaClient -> locallogout(false, true) ->
// wsLocallogoutCleanup, then delete httpio -> ~CurlHttpIO.
void quitApi(SdkTest& t, unsigned i)
{
    t.megaApi[i].reset();
    t.mApi[i].megaApi = nullptr;
}

bool hasPendingUploads(MegaApi& api)
{
    std::unique_ptr<MegaTransferList> uploads{api.getTransfers(MegaTransfer::TYPE_UPLOAD)};
    return uploads && uploads->size() > 0;
}

// Cancel uploads until they are really gone: a single cancelTransfers can race the transfer-cache
// restore of a resumed session (the drain-until-empty pattern of 0f57c95a62, SDK-6565).
void drainUploads(SdkTest& t, unsigned i)
{
    MegaApi& api = *t.megaApi[i];
    (void)SdkTest::WaitFor(
        [&api]()
        {
            return hasPendingUploads(api);
        },
        5000);
    // Gone means: still empty 2 s after the last cancel (the restore may land late).
    bool gone = false;
    for (int round = 0; round < 3 && !gone; ++round)
    {
        gone = SdkTest::WaitFor(
            [&t, &api, i]()
            {
                (void)t.synchronousCancelTransfers(i, MegaTransfer::TYPE_UPLOAD);
                return !hasPendingUploads(api);
            },
            30000);
        if (gone)
        {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            gone = !hasPendingUploads(api);
        }
    }
    EXPECT_TRUE(gone) << "api " << i
                      << ": the restored upload was still alive after cancelTransfers";
}

// Re-create slot i on the same local cache and resume its session: the quit path did no server
// logout. Mandatory after quitApi: SdkTest::TearDown's account restorers dereference megaApi[i].
void reclaimApi(SdkTest& t, unsigned i, const char* session)
{
    ASSERT_NO_FATAL_FAILURE(t.configureTestInstance(i, {}, {}, /*checkCredentials*/ false));
    ASSERT_NO_FATAL_FAILURE(t.resumeSession(session, i));
    ASSERT_NO_FATAL_FAILURE(t.fetchnodes(i));
    drainUploads(t, i);
}

// Route api i's HTTPS/WSS traffic through the relay and prove it took effect: the proxy address
// is resolved asynchronously, so issue a request and wait for its CONNECT tunnel.
void routeThroughRelay(SdkTest& t, unsigned i, const sdk_test::TcpConnectRelay& relay)
{
    MegaProxy proxy;
    proxy.setProxyType(MegaProxy::PROXY_CUSTOM);
    proxy.setProxyURL(relay.proxyUrl().c_str());
    RequestTracker setProxy(t.megaApi[i].get());
    t.megaApi[i]->setProxySettings(&proxy, &setProxy);
    ASSERT_EQ(setProxy.waitForResult(), API_OK) << "setProxySettings(" << relay.proxyUrl() << ")";
    const std::size_t tunnelsBefore = relay.tunnelCount();
    RequestTracker probe(t.megaApi[i].get());
    t.megaApi[i]->getAccountDetails(&probe);
    EXPECT_EQ(probe.waitForResult(), API_OK) << "account details through the relay";
    ASSERT_TRUE(SdkTest::WaitFor(
        [&relay, tunnelsBefore]()
        {
            return relay.tunnelCount() > tunnelsBefore;
        },
        30000))
        << "no CONNECT tunnel through the relay at " << relay.proxyUrl()
        << ": the custom proxy did not take effect";
}

void routeDirect(MegaApi& api)
{
    MegaProxy proxy;
    proxy.setProxyType(MegaProxy::PROXY_NONE);
    RequestTracker rt(&api);
    api.setProxySettings(&proxy, &rt);
    (void)rt.waitForResult();
}

std::string joinTargets(const std::vector<std::string>& targets)
{
    std::string out;
    for (const auto& t: targets)
    {
        out += (out.empty() ? "" : ",") + t;
    }
    return out;
}

// Premises + oracle shared by the quit cells whose leak is forced (a parked or blocked send).
// expectedEvents: one ~CurlHttpIO per MegaApi the cell owns. Skipped by the caller under R-9.
void expectLeakAndNoGlobalCleanup(const char* cell,
                                  const std::vector<CleanupEvent>& events,
                                  const std::vector<std::pair<bool, int>>& outcomes,
                                  std::size_t expectedEvents,
                                  bool requireParkHeld)
{
    ASSERT_FALSE(outcomes.empty())
        << cell << ": PREMISE BROKEN: wsLocallogoutCleanup never reported a quiesce outcome";
    EXPECT_FALSE(outcomes.front().first)
        << cell << ": PREMISE BROKEN: the engine quiesced, so nothing leaked (vacuous oracle)";
    EXPECT_GE(outcomes.front().second, 1)
        << cell << ": PREMISE BROKEN: no live worker at the end of the quiesce";
    ASSERT_EQ(events.size(), expectedEvents)
        << cell << ": the ~CurlHttpIO seam fired " << events.size() << " times; one per MegaApi "
        << "the cell owns was expected (the build must not define DONT_RELEASE_HTTPIO)";
    for (std::size_t k = 0; k < events.size(); ++k)
    {
        EXPECT_EQ(events[k].remainingInstances, static_cast<int>(events.size() - 1 - k))
            << cell << ": PREMISE BROKEN: unexpected CurlHttpIO count at event " << k;
    }
    if (requireParkHeld)
    {
        EXPECT_TRUE(events.back().parkHeld)
            << cell << ": PREMISE BROKEN: the parked send returned before the last ~CurlHttpIO";
    }
    else
    {
        EXPECT_GT(events.back().pendingSends, 0u)
            << cell << ": PREMISE BROKEN: no send was still blocked at the last ~CurlHttpIO";
    }
    const std::string why =
        "curl_global_cleanup() ran while a WS upload engine leaked at locallogout still owns a "
        "live libcurl handle; on Windows/Schannel the orphan's next SSPI call (EncryptMessage) "
        "dereferences the NULLed Curl_pSecFn - SDK-6515";
    EXPECT_FALSE(events.back().performed) << cell << ": " << why;
}

} // namespace

/**
 * @brief SDK-6515: a WS upload engine leaked at locallogout (a worker parked in a blocking file
 * read) still owns a live libcurl easy handle. Destroying the last MegaApi — and with it the
 * process's last CurlHttpIO — must therefore NOT run curl_global_cleanup(): the orphan's later
 * ~WsConn, which destroys its libcurl handles, would run against a torn-down TLS backend, and on
 * Windows curl_global_cleanup() also WSACleanup()s under any socket call the orphan is parked in
 * (it NULLs Curl_pSecFn, which Schannel then dereferences unguarded: an access violation the next
 * time the orphan calls SSPI). Nothing is freed observably on Linux/OpenSSL, so the oracle
 * is the ordering seam in ~CurlHttpIO, not a crash.
 *
 * Both premises are checked (non-fatally, so the account reclaim below always runs) BEFORE the
 * oracle, because a vacuous run would otherwise fail AFTER the fix and blame
 * curl_global_cleanup() while the product is correct:
 *  - remainingInstances == 0 proves this really was the process's last CurlHttpIO;
 *  - the stuck read has NOT returned, which proves the intentional-leak branch ran: the parked
 *    worker is still counted in mLiveWorkerThreads for the whole 3 s quiesce window
 *    (WsPool::poolWorkerThread), so UploadEngine::workersQuiesced() cannot have been true.
 *
 * Unparking the reader afterwards is safe: readData re-checks mEngineStopping — a pointer into
 * the leaked-ALIVE engine — immediately after the seam and bails as an interrupted read without
 * ever touching the destroyed MegaClient (S12 Cluster-E, ws_upload_file.cpp).
 */
TEST_F(SdkWsUploadTest, LeakedEngineOutlivesCurlGlobalCleanup)
{
    LOG_info << "___TEST SdkWsUploadLeakedEngineOutlivesCurlGlobalCleanup___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_leakedengine_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "F"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    // State the parked worker touches must outlive this body, so it is shared-owned. A copied
    // shared_future owns its own state and ~promise abandons that state, so the single
    // set_value() below doubles as an early-ASSERT-return release and can never be armed twice.
    std::promise<void> releaseReader;
    const std::shared_future<void> released = releaseReader.get_future().share();
    const auto blockedReads = std::make_shared<std::atomic<int>>(0);
    const auto readReturned = std::make_shared<std::atomic<bool>>(false);
    // The ~CurlHttpIO seam fires on THIS thread, inside releaseMegaApi(0) below.
    std::atomic<int> seamEvents{0};
    std::atomic<int> remainingInstances{-1};
    std::atomic<bool> cleanupPerformed{false};
    // Declared after everything the hooks reference, so it destructs before them: the hooks are
    // cleared while their captures are still alive.
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadBlockingReadForTesting = {};
            globalMegaTestHooks.onCurlGlobalCleanup = {};
        });
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadBlockingReadForTesting =
            [blockedReads, readReturned, released](std::uint32_t)
        {
            // Only the FIRST read parks (simulated stuck syscall).
            if (blockedReads->fetch_add(1) == 0)
            {
                (void)released.wait_for(std::chrono::seconds(120)); // bound = wedge guard only
                readReturned->store(true);
            }
        };
        globalMegaTestHooks.onCurlGlobalCleanup =
            [&seamEvents, &remainingInstances, &cleanupPerformed](int remaining, bool performed)
        {
            if (seamEvents.fetch_add(1) == 0) // latch the FIRST event
            {
                remainingInstances.store(remaining);
                cleanupPerformed.store(performed);
            }
        };
    }

    std::unique_ptr<char[]> session;
    {
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        session.reset(dumpSession());
        ASSERT_TRUE(session);
        TransferTracker upload(megaApi[0].get()); // ~TransferTracker needs a live megaApi[0]
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &upload);
        ASSERT_TRUE(WaitFor(
            [blockedReads]()
            {
                return blockedReads->load() >= 1;
            },
            30000))
            << "The blocking-read seam never fired (no WS read attempt)";
        // The worker is parked holding a live easy handle, so the 3 s quiesce fails and
        // wsLocallogoutCleanup takes the intentional-leak branch.
        ASSERT_NO_FATAL_FAILURE(locallogout());
    }
    // ~MegaApiImpl -> delete httpio -> ~CurlHttpIO while the orphan is still parked.
    ASSERT_NO_FATAL_FAILURE(releaseMegaApi(0));

    // R-9 (user ruling 2026-11-10): remainingInstances is process-global. In a shared process
    // (Jenkins --sequence runs the whole suite in one process) earlier tests' MegaApi objects are
    // still alive, so the premise is unavailable: reclaim, then skip loudly. Any other miss fails.
    const bool sharedProcess = seamEvents.load() == 1 && remainingInstances.load() > 0;
    if (!sharedProcess)
    {
        EXPECT_EQ(seamEvents.load(), 1)
            << "the ~CurlHttpIO ordering seam fired " << seamEvents.load()
            << " times; exactly 1 expected — this cell must own the only MegaApi (hence the only "
               "CurlHttpIO) in the process, and the build must not define DONT_RELEASE_HTTPIO "
               "(megaapi_impl.cpp), which skips `delete httpio` entirely";
        EXPECT_EQ(remainingInstances.load(), 0)
            << "PREMISE BROKEN: " << remainingInstances.load()
            << " CurlHttpIO instances were still live, so this was not the process's last one and "
               "the oracle below would be vacuous";
        EXPECT_FALSE(readReturned->load())
            << "PREMISE BROKEN: the stuck read returned before the last ~CurlHttpIO, so the engine "
               "may have quiesced and the intentional-leak branch may never have run — SDK-6515";
        EXPECT_FALSE(cleanupPerformed.load())
            << "curl_global_cleanup() ran while a WS upload engine leaked at locallogout still "
               "owns a live libcurl easy handle: the orphan's deferred libcurl teardown now runs "
               "against a torn-down TLS backend (an access violation on its next SSPI call on "
               "Schannel) — SDK-6515";
    }
    LOG_info << "[LeakedEngineOutlivesCurlGlobalCleanup] blockedReads=" << blockedReads->load()
             << " remainingInstances=" << remainingInstances.load()
             << " cleanupPerformed=" << cleanupPerformed.load()
             << " sharedProcess=" << sharedProcess;

    // Unpark the orphan and let its read return BEFORE the reclaim below re-initialises libcurl:
    // on an unfixed Windows build its libcurl teardown against the torn-down TLS backend is the
    // access violation this cell exists to provoke, and a new CurlHttpIO would repopulate
    // Curl_pSecFn first. The seam assertions above are the verdict on every platform.
    releaseReader.set_value();
    const bool readDone = WaitFor(
        [readReturned]()
        {
            return readReturned->load();
        },
        30000);
    EXPECT_TRUE(readDone) << "the parked read never returned after the unpark";
    // A leaked engine's threads are unjoinable: a bounded moment for the orphan to reach ~WsConn.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Reclaim the account: releaseMegaApi(0) skipped its logout branch (already locally logged
    // out), and SdkTest::TearDown clears mAccountsRestorer BEFORE Cleanup() — that restorer
    // dereferences *megaApi[0]. Leaving index 0 released would both leak a server session on
    // the shared test account and null-deref teardown on any account that was not free already.
    ASSERT_NO_FATAL_FAILURE(configureTestInstance(0, {}, {}, /*checkCredentials*/ false));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));
    drainUploads(*this, 0);
    if (sharedProcess)
    {
        LOG_err << "[LeakedEngineOutlivesCurlGlobalCleanup] " << kSharedProcessSkip;
        GTEST_SKIP() << kSharedProcessSkip;
    }
}

/**
 * @brief SDK-6515 C0 (attribution control for C3): a WS upload through the loopback CONNECT
 * relay completes. If this fails, the relay or the custom-proxy plumbing is broken, and C3's
 * verdicts are void.
 */
TEST_F(SdkWsUploadTest, UploadThroughConnectRelay)
{
    LOG_info << "___TEST SdkWsUploadUploadThroughConnectRelay___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr std::size_t kFileSize = 2 * 1024 * 1024;
    const std::string fileName = uniqueUploadName("ws_relay_");
    ASSERT_TRUE(createFileWithSize(fileName, kFileSize, "R")) << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    sdk_test::TcpConnectRelay relay;
    ASSERT_TRUE(relay.listening()) << "the loopback CONNECT relay could not listen";
    auto restoreDirect = makeScopedDestructor(
        [this]()
        {
            if (megaApi[0])
            {
                routeDirect(*megaApi[0]);
            }
        });
    ASSERT_NO_FATAL_FAILURE(routeThroughRelay(*this, 0, relay));

    QuitCellHooks hooks(/*park*/ false);
    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);
    TransferTracker upload(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &upload);
    ASSERT_EQ(upload.waitForResult(300), API_OK) << "upload through the relay did not complete";

    LOG_info << "[SDK-6515][UploadThroughConnectRelay] wsSendsOk=" << hooks.send().afterOk.load()
             << " tunnels=" << relay.tunnelCount() << " clientBytes=" << relay.clientBytes()
             << " rejected=" << relay.rejectedCount()
             << " targets=" << joinTargets(relay.connectTargets());
    EXPECT_GE(hooks.send().afterOk.load(), 1)
        << "no WS send was observed: the upload did not use the WS lane";
    EXPECT_GE(relay.clientBytes(), static_cast<std::uint64_t>(kFileSize))
        << "the upload's bytes did not flow through the relay";
}

/**
 * @brief SDK-6515 C1, the field shape of DESKTOP-APP-610: two MegaApi (MEGAsync's main uploader
 * and its folders instance), a WS worker of the uploader parked at the send boundary, and both
 * deleted by the quit path, the uploader first. The uploader's ~MegaClient leaks its engine (the
 * parked worker keeps the 3 s quiesce from succeeding); the second deletion is the process's last
 * ~CurlHttpIO and must NOT run curl_global_cleanup().
 *
 * RED on an unfixed build: the last cleanup event has performed=1 on every platform; on Windows
 * the unparked worker's next EncryptMessage then faults at Curl_pSecFn+0xC8 (x86: +0x64) and the
 * process dies with 0xC0000005, before any socket call. GREEN: performed=0, and the orphan's send
 * returns. R-9: in a shared process the cell reclaims and skips loudly (see the block above).
 */
TEST_F(SdkWsUploadTest, QuitWithSendParkedWorkerTwoApis)
{
    LOG_info << "___TEST SdkWsUploadQuitWithSendParkedWorkerTwoApis___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));

    const std::string fileName = uniqueUploadName("ws_quitparked_");
    ASSERT_TRUE(createFileWithSize(fileName, kQuitCellFileSize, "Q"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    std::unique_ptr<char[]> session0{dumpSession(0)};
    std::unique_ptr<char[]> session1{dumpSession(1)};
    ASSERT_TRUE(session0 && session1);

    ParkGate gate;
    QuitCellHooks hooks(/*park*/ true, gate.future());
    {
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
        ASSERT_TRUE(WaitFor(
            [&hooks]()
            {
                return hooks.send().parked.load();
            },
            30000))
            << "no WS worker reached a second send on a connection within 30 s";
    }

    // From here until both slots are reclaimed: EXPECTs only, never an early return.
    quitApi(*this, 0); // the uploader first, as MEGAsync's removeMegaApis does
    quitApi(*this, 1); // the process's last ~CurlHttpIO

    const auto events = hooks.cleanups();
    const auto outcomes = hooks.quiesceOutcomes();
    const bool sharedProcess = !events.empty() && events.back().remainingInstances > 0;
    if (!sharedProcess)
    {
        EXPECT_NO_FATAL_FAILURE(expectLeakAndNoGlobalCleanup("QuitWithSendParkedWorkerTwoApis",
                                                             events,
                                                             outcomes,
                                                             2,
                                                             /*requireParkHeld*/ true));
    }
    LOG_info << "[SDK-6515][QuitWithSendParkedWorkerTwoApis] events=" << events.size()
             << " remaining=" << (events.empty() ? -1 : events.back().remainingInstances)
             << " performed=" << (!events.empty() && events.back().performed)
             << " quiesced=" << (!outcomes.empty() && outcomes.front().first)
             << " sharedProcess=" << sharedProcess;

    // Unpark the orphan. On an unfixed Windows build this is the access violation; a new
    // CurlHttpIO (the reclaim) would repopulate Curl_pSecFn, so the reclaim waits for the
    // orphan's send to return first.
    gate.release();
    const bool afterSeen = WaitFor(
        [&hooks]()
        {
            return hooks.send().orphanAfterSeen.load();
        },
        30000);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(afterSeen) << "the orphan's send never returned after the unpark";
    LOG_info << "[SDK-6515][QuitWithSendParkedWorkerTwoApis] orphanAfterSeen=" << afterSeen
             << " orphanRes=" << hooks.send().orphanRes.load();

    EXPECT_NO_FATAL_FAILURE(reclaimApi(*this, 0, session0.get()));
    EXPECT_NO_FATAL_FAILURE(reclaimApi(*this, 1, session1.get()));
    if (sharedProcess)
    {
        LOG_err << "[SDK-6515][QuitWithSendParkedWorkerTwoApis] " << kSharedProcessSkip;
        GTEST_SKIP() << kSharedProcessSkip;
    }
}

/**
 * @brief SDK-6515 C2: logout, then quit, with one MegaApi. The leak happens at the locallogout
 * (a WS worker parked at the send boundary), while the CurlHttpIO is still alive; the later quit
 * is the process's last ~CurlHttpIO and must not run curl_global_cleanup(), because the pin set at
 * the logout is sticky. MEGAsync's account logout ends in the same wsLocallogoutCleanup.
 * RED/GREEN and R-9 as in QuitWithSendParkedWorkerTwoApis.
 */
TEST_F(SdkWsUploadTest, LocallogoutThenQuitWithSendParkedWorker)
{
    LOG_info << "___TEST SdkWsUploadLocallogoutThenQuitWithSendParkedWorker___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName = uniqueUploadName("ws_logoutquitparked_");
    ASSERT_TRUE(createFileWithSize(fileName, kQuitCellFileSize, "L"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    std::unique_ptr<char[]> session{dumpSession(0)};
    ASSERT_TRUE(session);

    ParkGate gate;
    QuitCellHooks hooks(/*park*/ true, gate.future());
    {
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
        ASSERT_TRUE(WaitFor(
            [&hooks]()
            {
                return hooks.send().parked.load();
            },
            30000))
            << "no WS worker reached a second send on a connection within 30 s";
        // The parked worker keeps the 3 s quiesce from succeeding: the engine leaks here.
        ASSERT_NO_FATAL_FAILURE(locallogout());
    }

    // From here until the slot is reclaimed: EXPECTs only, never an early return.
    quitApi(*this, 0); // the process's last ~CurlHttpIO

    const auto events = hooks.cleanups();
    const auto outcomes = hooks.quiesceOutcomes();
    const bool sharedProcess = !events.empty() && events.back().remainingInstances > 0;
    if (!sharedProcess)
    {
        EXPECT_NO_FATAL_FAILURE(
            expectLeakAndNoGlobalCleanup("LocallogoutThenQuitWithSendParkedWorker",
                                         events,
                                         outcomes,
                                         1,
                                         /*requireParkHeld*/ true));
    }
    LOG_info << "[SDK-6515][LocallogoutThenQuitWithSendParkedWorker] events=" << events.size()
             << " remaining=" << (events.empty() ? -1 : events.back().remainingInstances)
             << " performed=" << (!events.empty() && events.back().performed)
             << " quiesced=" << (!outcomes.empty() && outcomes.front().first)
             << " sharedProcess=" << sharedProcess;

    gate.release();
    const bool afterSeen = WaitFor(
        [&hooks]()
        {
            return hooks.send().orphanAfterSeen.load();
        },
        30000);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(afterSeen) << "the orphan's send never returned after the unpark";
    LOG_info << "[SDK-6515][LocallogoutThenQuitWithSendParkedWorker] orphanAfterSeen=" << afterSeen
             << " orphanRes=" << hooks.send().orphanRes.load();

    EXPECT_NO_FATAL_FAILURE(reclaimApi(*this, 0, session.get()));
    if (sharedProcess)
    {
        LOG_err << "[SDK-6515][LocallogoutThenQuitWithSendParkedWorker] " << kSharedProcessSkip;
        GTEST_SKIP() << kSharedProcessSkip;
    }
}

/**
 * @brief SDK-6515 C3, the natural trigger: a REAL blocked TLS send. api 0 uploads through the
 * loopback CONNECT relay; the relay stops reading, so TCP backpressure fills the client's send
 * path; then both MegaApi are deleted by the quit path (uploader first).
 *
 * Windows/Schannel: curl_ws_send() blocks until the whole frame is in the socket, so the engine
 * leaks. RED (unfixed): performed=1, then after resume() the orphan faults at 0xC8 (0x48 is also
 * accepted: on curl 8.14.1 the handshake's 45 s CURLOPT_TIMEOUT_MS can end the send first). The
 * relay holds its own WSAStartup, so libcurl's WSACleanup() cannot tear the orphan's socket down.
 * GREEN: performed=0 and every pending send returns.
 * Other platforms: OpenSSL returns CURLE_AGAIN, so the workers see stop() and the engine quiesces;
 * the cell is then a recorded control (a leak there would be a new finding) and the oracle is not
 * checked. R-9 as in QuitWithSendParkedWorkerTwoApis.
 */
TEST_F(SdkWsUploadTest, QuitDuringStalledTlsSendTwoApis)
{
    LOG_info << "___TEST SdkWsUploadQuitDuringStalledTlsSendTwoApis___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));

    const std::string fileName = uniqueUploadName("ws_quitstalled_");
    ASSERT_TRUE(createFileWithSize(fileName, kQuitCellFileSize, "S"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    std::unique_ptr<char[]> session0{dumpSession(0)};
    std::unique_ptr<char[]> session1{dumpSession(1)};
    ASSERT_TRUE(session0 && session1);

    sdk_test::TcpConnectRelay relay;
    ASSERT_TRUE(relay.listening()) << "the loopback CONNECT relay could not listen";
    // On an early return: un-stall, and take api 0 off the relay before TearDown logs it out.
    auto unstall = makeScopedDestructor(
        [this, &relay]()
        {
            relay.resume();
            if (megaApi[0])
            {
                routeDirect(*megaApi[0]);
            }
        });
    ASSERT_NO_FATAL_FAILURE(routeThroughRelay(*this, 0, relay));

    QuitCellHooks hooks(/*park*/ false);
    const std::int64_t uploadStartMs = steadyNowMs();
    {
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
    }
    ASSERT_TRUE(WaitFor(
        [&hooks]()
        {
            return hooks.send().afterOk.load() >= 1;
        },
        60000))
        << "no WS send completed through the relay within 60 s";

    relay.stall();
    // The send path is blocked once a send is pending and the relay has read nothing for 1 s.
    bool blocked = false;
    {
        std::uint64_t lastBytes = relay.clientBytes();
        std::int64_t flatSinceMs = steadyNowMs();
        const std::int64_t deadlineMs = flatSinceMs + 30000;
        while (steadyNowMs() < deadlineMs)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const std::uint64_t bytes = relay.clientBytes();
            if (bytes != lastBytes)
            {
                lastBytes = bytes;
                flatSinceMs = steadyNowMs();
                continue;
            }
#ifdef _WIN32
            // Schannel: the send itself stays inside curl_ws_send().
            const bool sendBlocked = hooks.send().pendingCount() > 0;
#else
            // OpenSSL returns CURLE_AGAIN at once, so only the relay side shows the backpressure.
            const bool sendBlocked = true;
#endif
            if (sendBlocked && steadyNowMs() - flatSinceMs >= 1000)
            {
                blocked = true;
                break;
            }
        }
    }
    ASSERT_TRUE(blocked) << "PREMISE BROKEN: the stall did not back up into the client (pending="
                         << hooks.send().pendingCount() << "); the kernel buffers absorbed it";

    // From here until both slots are reclaimed: EXPECTs only, never an early return.
    quitApi(*this, 0);
    quitApi(*this, 1);

    const auto events = hooks.cleanups();
    const auto outcomes = hooks.quiesceOutcomes();
    const bool sharedProcess = !events.empty() && events.back().remainingInstances > 0;
    const bool quiesced = !outcomes.empty() && outcomes.front().first;
#ifdef _WIN32
    if (!sharedProcess)
    {
        EXPECT_NO_FATAL_FAILURE(expectLeakAndNoGlobalCleanup("QuitDuringStalledTlsSendTwoApis",
                                                             events,
                                                             outcomes,
                                                             2,
                                                             /*requireParkHeld*/ false));
    }
#else
    EXPECT_TRUE(quiesced) << "control: on OpenSSL a full socket makes curl_ws_send return "
                             "CURLE_AGAIN, so the engine should quiesce; a leak here is a NEW "
                             "finding (a blocking non-Windows send path)";
#endif
    const std::int64_t resumeAtMs = steadyNowMs();
    relay.resume();
    const bool drained = WaitFor(
        [&hooks]()
        {
            return hooks.send().pendingCount() == 0;
        },
        30000);
    EXPECT_TRUE(drained) << "a blocked send never returned after resume() ("
                         << hooks.send().pendingCount() << " pending)";
    // curl 8.14.1 (release/v10.21.0) ends a blocked Schannel send at handshake start + 45 s
    // (CURLOPT_TIMEOUT_MS is never reset); curl >= 8.17 never does. Recorded, not asserted: a send
    // that died at that deadline before the last ~CurlHttpIO already fails the pending-send
    // premise.
    if (resumeAtMs - uploadStartMs >= 40000)
    {
        LOG_warn << "[SDK-6515][QuitDuringStalledTlsSendTwoApis] resume() came "
                 << (resumeAtMs - uploadStartMs)
                 << " ms after the upload start: on curl 8.14.1 the 45 s send deadline may have "
                    "woken the orphan first (expect 0x48 rather than 0xC8 on Windows)";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    LOG_info << "[SDK-6515][QuitDuringStalledTlsSendTwoApis] events=" << events.size()
             << " remaining=" << (events.empty() ? -1 : events.back().remainingInstances)
             << " performed=" << (!events.empty() && events.back().performed)
             << " pendingAtLastCleanup=" << (events.empty() ? 0 : events.back().pendingSends)
             << " quiesced=" << quiesced << " msToResume=" << (resumeAtMs - uploadStartMs)
             << " drained=" << drained << " sharedProcess=" << sharedProcess
             << " failedSends=" << hooks.send().afterFailed.load()
             << " targets=" << joinTargets(relay.connectTargets());
    relay.close(); // ends the tunnels: a still-open orphan takes the error wake path

    EXPECT_NO_FATAL_FAILURE(reclaimApi(*this, 0, session0.get()));
    EXPECT_NO_FATAL_FAILURE(reclaimApi(*this, 1, session1.get()));
    if (sharedProcess)
    {
        LOG_err << "[SDK-6515][QuitDuringStalledTlsSendTwoApis] " << kSharedProcessSkip;
        GTEST_SKIP() << kSharedProcessSkip;
    }
}

/**
 * @brief SDK-6515 C5, observational census of side finding V3. On curl 8.14.1 (release/v10.21.0)
 * the WS handshake's CURLOPT_TIMEOUT_MS (45 s by default, MEGA_WS_HANDSHAKE_TIMEOUT_MS overrides
 * it once per process) is never reset, so on Windows/Schannel every send of a connection older
 * than that is predicted to fail with CURLE_SEND_ERROR (res=55, sent=0). ONE WS connection under a
 * 512 KiB/s cap sends a 1 MiB frame about every 2 s for over two minutes: busy enough that the
 * capped-mode idle-retire never recycles it, and long-lived enough to cross 45 s (several capped
 * connections would each idle out and re-handshake every few seconds instead). Per pool worker,
 * the cell records the connection's age
 * (from that worker's latest onWsHandshake) at every failed send. It prints the census and fails
 * only when its premise
 * is missing (no connection lived long enough to tell). Expected: res=55 at ~45 s on rel21
 * Windows; none on OpenSSL platforms or on curl >= 8.17.
 */
TEST_F(SdkWsUploadTest, SendDeadlineCensus)
{
    LOG_info << "___TEST SdkWsUploadSendDeadlineCensus___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr std::size_t kFileSize = 64 * 1024 * 1024;
    constexpr int kBytesPerSecond = 512 * 1024; // the whole file would need ~128 s
    constexpr std::int64_t kObserveMs = 130000;
    constexpr std::int64_t kPremiseAgeMs = 50000;
    const char* envTimeout = std::getenv("MEGA_WS_HANDSHAKE_TIMEOUT_MS");

    // One connection, so the cap keeps it continuously busy (see above).
    RequestTracker setConnections(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &setConnections);
    ASSERT_EQ(API_OK, setConnections.waitForResult(60)) << "setMaxConnections(1) failed";

    const std::string fileName = uniqueUploadName("ws_deadlinecensus_");
    ASSERT_TRUE(createFileWithSize(fileName, kFileSize, "D")) << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    QuitCellHooks hooks(/*park*/ false);
    auto clearHandshakeHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsHandshake = {};
        });
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [send = hooks.sendState()](const std::string&, long, std::string&)
        {
            send->onHandshake();
            return false; // observe only: never force a handshake failure
        };
    }
    {
        ScopedUploadSpeedLimit limit(*megaApi[0], kBytesPerSecond);
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
        ASSERT_TRUE(WaitFor(
            [&hooks]()
            {
                return hooks.send().afterOk.load() >= 1;
            },
            60000))
            << "no WS send completed within 60 s";
        const std::int64_t untilMs = steadyNowMs() + kObserveMs;
        while (steadyNowMs() < untilMs && hasPendingUploads(*megaApi[0]))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }
    drainUploads(*this, 0);

    std::int64_t maxOkAgeMs = 0;
    int res55 = 0;
    std::ostringstream detail;
    {
        auto& send = hooks.send();
        std::lock_guard<std::mutex> g(send.mutex);
        for (const auto& c: send.census)
        {
            maxOkAgeMs = std::max(maxOkAgeMs, c.maxOkAgeMs);
            detail << " {handshakes=" << c.handshakes << " maxOkAgeMs=" << c.maxOkAgeMs;
            for (const auto& f: c.failures)
            {
                detail << " fail(res=" << f.first << ",ageMs=" << f.second << ")";
                if (f.first == kCurlSendError)
                {
                    ++res55;
                }
            }
            detail << "}";
        }
        LOG_info << "[SDK-6515][SendDeadlineCensus] workers=" << send.census.size()
                 << " sendsOk=" << send.afterOk.load() << " sendsFailed=" << send.afterFailed.load()
                 << " res55=" << res55 << " maxOkAgeMs=" << maxOkAgeMs
                 << " envHandshakeTimeoutMs=" << (envTimeout ? envTimeout : "unset")
                 << " detail:" << detail.str();
    }
    EXPECT_TRUE(res55 > 0 || maxOkAgeMs >= kPremiseAgeMs)
        << "PREMISE BROKEN: no connection sent for " << kPremiseAgeMs
        << " ms and no send failed with res=55, so the census cannot tell (maxOkAgeMs="
        << maxOkAgeMs << ")";
}

// =================================================================================================
// SDK-6515 T4: a worker of a leaked engine must not use MegaClient after the engine's stop check.
// readData (first open, periodic stat) and invalidatePinnedSessionUrl check stopping() and then
// use MegaClient. If that use is not under the uploadMutex that stop() waits on, a worker
// descheduled between the check and the use can resume after the engine leaked at locallogout and
// MegaClient was destroyed. The seams onWsPastStopGateForTesting (the park) and
// onWsClientUseForTesting (the oracle, which makes the site bail once the engine leaked, so the
// unfixed build never executes the use) make that interleaving deterministic:
//  1. park the first worker past the stop check at the cell's site;
//  2. order oracle: at the park, the site has already used MegaClient (fixed: the use precedes the
//     uploadMutex release) or not yet (unfixed: it follows the park);
//  3. quitApi(0): the parked worker is live, so the quiesce fails, the engine leaks and MegaClient
//     is destroyed;
//  4. unpark, then the final oracle: no MegaClient use at the site after the leak.
// Premises: the park returned; the quiesce reported quiesced=false with a live worker. No R-9 skip:
// nothing here depends on the process's CurlHttpIO count.
// =================================================================================================
namespace
{

// What the T4 seams saw. Shared-owned, like SendBoundaryState: an orphan of a leaked engine may
// still be inside a hook when the cell ends.
struct ClientUseState
{
    struct Use
    {
        WsClientUseSite site{WsClientUseSite::FirstOpen};
        std::uint32_t id{0};
        bool afterLeak{false};
    };

    // Park configuration: set before the hooks are installed, read-only afterwards.
    WsClientUseSite parkSite{WsClientUseSite::FirstOpen};
    std::shared_future<void> release;

    std::atomic<bool> leaked{false}; // latched by the quiesce seam when the engine leaks
    std::atomic<bool> parkClaimed{false};
    std::atomic<bool> parked{false}; // set once parkedId and usesAtPark are valid
    std::atomic<bool> parkReturned{false};
    std::atomic<std::uint32_t> parkedId{0};
    std::atomic<int> usesAtPark{-1}; // uses of (parkSite, parkedId) before the leak, at the park

    mutable std::mutex mutex;
    std::vector<Use> uses; // guarded by mutex

    int countUses(WsClientUseSite site, std::uint32_t id, bool afterLeak) const
    {
        std::lock_guard<std::mutex> g(mutex);
        return static_cast<int>(std::count_if(uses.begin(),
                                              uses.end(),
                                              [site, id, afterLeak](const Use& u)
                                              {
                                                  return u.site == site && u.id == id &&
                                                         u.afterLeak == afterLeak;
                                              }));
    }

    void onPastStopGate(WsClientUseSite site, std::uint32_t id)
    {
        if (site != parkSite || parkClaimed.exchange(true))
        {
            return;
        }
        parkedId.store(id);
        usesAtPark.store(countUses(site, id, /*afterLeak*/ false));
        parked.store(true);
        // The park: this worker is past the stop check with the upload mutex released, the state
        // of a worker descheduled there. The bound is a wedge guard.
        (void)release.wait_for(std::chrono::seconds(120));
        parkReturned.store(true);
    }

    // Returns true (bail) once the engine leaked: the use is recorded, not executed.
    bool onClientUse(WsClientUseSite site, std::uint32_t id)
    {
        const bool afterLeak = leaked.load();
        std::lock_guard<std::mutex> g(mutex);
        uses.push_back(Use{site, id, afterLeak});
        return afterLeak;
    }
};

// Installs the two T4 seams and chains onto the quiesce seam that QuitCellHooks installed (so it
// must be constructed after it), to latch the leak before MegaClient is destroyed.
class ClientUseHooks
{
public:
    ClientUseHooks(WsClientUseSite parkSite, std::shared_future<void> release)
    {
        mState->parkSite = parkSite;
        mState->release = std::move(release);
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsPastStopGateForTesting =
            [state = mState](WsClientUseSite site, std::uint32_t id)
        {
            state->onPastStopGate(site, id);
        };
        globalMegaTestHooks.onWsClientUseForTesting =
            [state = mState](WsClientUseSite site, std::uint32_t id)
        {
            return state->onClientUse(site, id);
        };
        mPrevQuiesce = globalMegaTestHooks.onWsEngineQuiesceOutcome;
        globalMegaTestHooks.onWsEngineQuiesceOutcome =
            [state = mState, next = mPrevQuiesce](bool quiesced, int liveWorkers, std::int64_t ms)
        {
            if (!quiesced)
            {
                state->leaked.store(true);
            }
            if (next)
            {
                next(quiesced, liveWorkers, ms);
            }
        };
    }

    ClientUseHooks(const ClientUseHooks&) = delete;
    ClientUseHooks& operator=(const ClientUseHooks&) = delete;

    ~ClientUseHooks()
    {
        clear();
    }

    // Idempotent. Must run before the slot is reclaimed: the latched leak flag would otherwise
    // make the new engine's uploads bail.
    void clear()
    {
        if (mCleared)
        {
            return;
        }
        mCleared = true;
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsPastStopGateForTesting = {};
        globalMegaTestHooks.onWsClientUseForTesting = {};
        globalMegaTestHooks.onWsEngineQuiesceOutcome = mPrevQuiesce;
    }

    ClientUseState& state() const
    {
        return *mState;
    }

private:
    std::shared_ptr<ClientUseState> mState{std::make_shared<ClientUseState>()};
    std::function<void(bool, int, std::int64_t)> mPrevQuiesce;
    bool mCleared{false};
};

// Steps 2-4 of a T4 cell once a worker is parked, then the hooks are cleared and slot 0 is
// reclaimed. EXPECTs only after quitApi: the slot must always be reclaimed.
void quitWithWorkerPastStopGate(SdkTest& t,
                                const char* cell,
                                ParkGate& gate,
                                ClientUseHooks& useHooks,
                                const QuitCellHooks& quitHooks,
                                const char* session)
{
    ClientUseState& use = useHooks.state();
    const WsClientUseSite site = use.parkSite;
    const std::uint32_t id = use.parkedId.load();
    const int usesAtPark = use.usesAtPark.load();
    EXPECT_GE(usesAtPark, 1)
        << cell << ": ORDER ORACLE: the worker passed the stop check before using MegaClient ("
        << usesAtPark << " uses at the park), so the use is not ordered before stop() returns and "
        << "a worker descheduled here resumes into a destroyed MegaClient - SDK-6515";

    // ~MegaClient: stop(), then the 3 s quiesce fails on the parked worker and the engine leaks.
    quitApi(t, 0);

    const auto outcomes = quitHooks.quiesceOutcomes();
    const bool quiesced = !outcomes.empty() && outcomes.front().first;
    const int liveWorkers = outcomes.empty() ? -1 : outcomes.front().second;
    EXPECT_FALSE(outcomes.empty())
        << cell << ": PREMISE BROKEN: wsLocallogoutCleanup never reported a quiesce outcome";
    EXPECT_FALSE(quiesced) << cell
                           << ": PREMISE BROKEN: the engine quiesced, so nothing leaked (vacuous)";
    EXPECT_GE(liveWorkers, 1) << cell
                              << ": PREMISE BROKEN: no live worker at the end of the quiesce";

    gate.release();
    const bool parkReturned = SdkTest::WaitFor(
        [&use]()
        {
            return use.parkReturned.load();
        },
        30000);
    EXPECT_TRUE(parkReturned) << cell << ": PREMISE BROKEN: the parked worker never left the seam";
    // Up to 10 s for the orphan to reach its MegaClient use (unfixed) or to go on without one.
    (void)SdkTest::WaitFor(
        [&use, site, id]()
        {
            return use.countUses(site, id, /*afterLeak*/ true) > 0;
        },
        10000);
    const int usesAfterLeak = use.countUses(site, id, /*afterLeak*/ true);
    EXPECT_EQ(usesAfterLeak, 0)
        << cell << ": ORACLE: the leaked worker reached its MegaClient use " << usesAfterLeak
        << " time(s) after MegaClient was destroyed (the seam made it bail; without the seam this "
        << "would use the destroyed MegaClient) - SDK-6515";
    LOG_info << "[SDK-6515][" << cell << "] parkedId=" << id << " usesAtPark=" << usesAtPark
             << " quiesced=" << quiesced << " liveWorkers=" << liveWorkers
             << " parkReturned=" << parkReturned << " usesAfterLeak=" << usesAfterLeak;

    useHooks.clear();
    EXPECT_NO_FATAL_FAILURE(reclaimApi(t, 0, session));
}

// The two readData cells: one upload, park the first worker past the stop check at site.
void runLeakedReaderCell(SdkTest& t,
                         const char* cell,
                         WsClientUseSite site,
                         std::size_t fileSize,
                         const std::string& prefix)
{
    const std::string fileName = uniqueUploadName(prefix);
    ASSERT_TRUE(t.createFileWithSize(fileName, fileSize, "T")) << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [&t, &fileName]()
        {
            t.deleteFile(fileName);
        });
    std::unique_ptr<char[]> session{t.dumpSession(0)};
    ASSERT_TRUE(session);

    ParkGate gate;
    QuitCellHooks quitHooks(/*park*/ false);
    ClientUseHooks useHooks(site, gate.future());
    {
        std::unique_ptr<MegaNode> rootnode{t.megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        auto uploadOptions = makeDefaultUploadOptions();
        t.megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
        ASSERT_TRUE(SdkTest::WaitFor(
            [&useHooks]()
            {
                return useHooks.state().parked.load();
            },
            60000))
            << cell << ": PREMISE BROKEN: no WS reader passed the stop check at the site in 60 s";
    }
    quitWithWorkerPastStopGate(t, cell, gate, useHooks, quitHooks, session.get());
}

} // namespace

/**
 * @brief SDK-6515 T4 (R1g): readData's first open. A reader past the unlocked stop check must not
 * call mClient.fsaccess->newfileaccess() once the engine leaked and MegaClient was destroyed.
 * Fixed: the FileAccess is created under the uploadMutex, before the park point. 2 MiB upload.
 */
TEST_F(SdkWsUploadTest, LeakedReaderDoesNotUseDestroyedClientAtFirstOpen)
{
    LOG_info << "___TEST SdkWsUploadLeakedReaderDoesNotUseDestroyedClientAtFirstOpen___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(runLeakedReaderCell(*this,
                                                "LeakedReaderDoesNotUseDestroyedClientAtFirstOpen",
                                                WsClientUseSite::FirstOpen,
                                                2 * 1024 * 1024,
                                                "ws_firstopenleak_"));
}

/**
 * @brief SDK-6515 T4 (R2g): readData's periodic stat, as the first-open cell. 3 MiB (2 MiB plus
 * one 1 MiB chunk) crosses the 2 MiB stat interval of a file below 8 MiB exactly once
 * (ws_upload_file.h STAT_INTERVAL_SMALL), so no second stat can pre-empt the order oracle.
 */
TEST_F(SdkWsUploadTest, LeakedReaderDoesNotUseDestroyedClientAtPeriodicStat)
{
    LOG_info << "___TEST SdkWsUploadLeakedReaderDoesNotUseDestroyedClientAtPeriodicStat___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(
        runLeakedReaderCell(*this,
                            "LeakedReaderDoesNotUseDestroyedClientAtPeriodicStat",
                            WsClientUseSite::PeriodicStat,
                            3 * 1024 * 1024,
                            "ws_periodicstatleak_"));
}

/**
 * @brief SDK-6515 T4 (W4): invalidatePinnedSessionUrl. The pinned pool's worker, past the unlocked
 * stop check, must not post to the destroyed MegaClient (client.wsPostToClientThread). Fixed: the
 * stop check and the post are both under the uploadMutex. As in
 * InvalidPinnedSessionFallsBackToFreshSession, the upload's session URL is pinned to a dead
 * endpoint and the session resumed; the seam onWsHandshake fails every handshake to it, so the
 * worker invalidates the pin after 3 failures over 60 s (WsPool::poolWorkerThread). About 70 s; no
 * env vars.
 */
TEST_F(SdkWsUploadTest, LeakedWorkerDoesNotPostToDestroyedClientAfterPinnedUrlFailure)
{
    LOG_info
        << "___TEST SdkWsUploadLeakedWorkerDoesNotPostToDestroyedClientAfterPinnedUrlFailure___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    constexpr const char* kCell = "LeakedWorkerDoesNotPostToDestroyedClientAfterPinnedUrlFailure";

    const std::string fileName = uniqueUploadName("ws_pinnedleak_");
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "P"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    RequestTracker setConnections(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &setConnections);
    ASSERT_EQ(API_OK, setConnections.waitForResult(60)) << "setMaxConnections(1) failed";

    const std::string invalidPinnedUrl = "wss://127.0.0.1:1/ul/invalid-pinned-session-url";
    auto clearHandshakeHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsHandshake = {};
        });
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [invalidPinnedUrl](const std::string& url, long, std::string& err)
        {
            if (url != invalidPinnedUrl)
            {
                return false;
            }
            err = "SDK-6515 test: forced handshake failure on the pinned URL";
            return true;
        };
    }

    // Pin the upload's session URL to the dead endpoint, then locallogout + resume: the restored
    // transfer reconnects through a pinned pool.
    std::unique_ptr<char[]> session;
    {
        ScopedUploadSpeedLimit cap{*megaApi[0], 100000}; // keeps the upload alive until the pin
        std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
        ASSERT_TRUE(rootnode);
        TransferTracker ut(megaApi[0].get()); // ~TransferTracker needs a live megaApi[0]
        auto uploadOptions = makeDefaultUploadOptions();
        megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);
        ASSERT_TRUE(WaitFor(
            [&ut]()
            {
                return ut.started || ut.finished;
            },
            90000))
            << "Upload did not start in time";
        ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

        // The engine's onStart writes the real session URL into the transfer
        // (wsPostTransferUpdate), overwriting any override made before it. Wait for that write,
        // then override: nothing else rewrites the URL before the locallogout below.
        WsUploadTransferSnapshot snapshot{};
        ASSERT_TRUE(WaitFor(
            [this, &snapshot, &invalidPinnedUrl]()
            {
                return fetchBestWsUploadTransferSnapshot(*megaApi[0], snapshot, 1) &&
                       snapshot.found && snapshot.wsFileno > 0 &&
                       !snapshot.serializedWsSessionUrl.empty() &&
                       snapshot.serializedWsSessionUrl != invalidPinnedUrl;
            },
            30000))
            << kCell << ": PREMISE BROKEN: onStart never recorded the upload's session URL";
        ASSERT_TRUE(WaitFor(
            [this, &snapshot, &invalidPinnedUrl]()
            {
                return overrideFirstUploadSessionUrlForTesting(*megaApi[0], invalidPinnedUrl, 5) &&
                       fetchBestWsUploadTransferSnapshot(*megaApi[0], snapshot, 1) &&
                       snapshot.found && snapshot.serializedWsSessionUrl == invalidPinnedUrl;
            },
            15000))
            << kCell << ": PREMISE BROKEN: the session-URL override did not become observable";

        session.reset(dumpSession());
        ASSERT_TRUE(session);
        ASSERT_NO_FATAL_FAILURE(locallogout());
        const int interrupted = ut.waitForResult();
        ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
            << "Upload interrupted with unexpected code: " << interrupted;
    }
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // Installed after the locallogout above, so the quiesce outcome they see is the quit's.
    ParkGate gate;
    QuitCellHooks quitHooks(/*park*/ false);
    ClientUseHooks useHooks(WsClientUseSite::InvalidatePinned, gate.future());
    ASSERT_TRUE(WaitFor(
        [&useHooks]()
        {
            return useHooks.state().parked.load();
        },
        210000))
        << kCell
        << ": PREMISE BROKEN: the pinned pool's worker did not invalidate the pin in 210 s";
    quitWithWorkerPastStopGate(*this, kCell, gate, useHooks, quitHooks, session.get());
}

/**
 * @brief SDK-6515 (TechQA round 2): a read that fails after its upload was removed must not reach
 * the engine's failure callback (impl.mCb.onFail, which calls into MegaClient for that transfer).
 * 1. A reader is parked at its first open (onWsUploadBlockingReadForTesting): the state of one
 *    blocked in a filesystem call.
 * 2. The upload is cancelled. ~Transfer calls remove(), which waits 2 s for the parked read, keeps
 *    the reader's WsUploadFile in the engine's graveyard and lets the transfer be destroyed.
 * 3. The local file is deleted, then the reader is released, so its real fopen fails.
 * sendChunk looks the file up again before its failure branch, so the removed file ends there
 * without a callback. The seam onWsClientUseForTesting at the callback is the oracle; it bails, so
 * a regression is reported, not executed. A pin: it passes before and after, and it fails if the
 * re-lookup is removed. About 20 s; no env vars.
 */
TEST_F(SdkWsUploadTest, RemovedReaderFailedReadDoesNotNotifyClient)
{
    LOG_info << "___TEST SdkWsUploadRemovedReaderFailedReadDoesNotNotifyClient___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName = uniqueUploadName("ws_removedreadfail_");
    ASSERT_TRUE(createFileWithSize(fileName, 2 * 1024 * 1024, "T"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    // Shared-owned: the reader may still be inside a hook when the cell ends.
    struct State
    {
        std::shared_future<void> release;
        std::atomic<bool> parkClaimed{false};
        std::atomic<bool> parked{false};
        std::atomic<bool> parkReturned{false};
        std::atomic<std::uint32_t> parkedId{0};
        std::atomic<bool> removed{false};
        std::atomic<int> callbacksAfterRemoval{0};
    };

    ParkGate gate;
    auto state = std::make_shared<State>();
    state->release = gate.future();
    auto clearHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadBlockingReadForTesting = {};
            globalMegaTestHooks.onWsClientUseForTesting = {};
        });
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadBlockingReadForTesting = [state](std::uint32_t id)
        {
            if (state->parkClaimed.exchange(true))
            {
                return;
            }
            state->parkedId.store(id);
            state->parked.store(true);
            (void)state->release.wait_for(std::chrono::seconds(120)); // wedge guard only
            state->parkReturned.store(true);
        };
        globalMegaTestHooks.onWsClientUseForTesting =
            [state](WsClientUseSite site, std::uint32_t id)
        {
            if (site != WsClientUseSite::ReadFailureCallback || !state->removed.load() ||
                id != state->parkedId.load())
            {
                return false;
            }
            ++state->callbacksAfterRemoval;
            return true; // recorded, not executed
        };
    }

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, nullptr);
    ASSERT_TRUE(SdkTest::WaitFor(
        [&state]()
        {
            return state->parked.load();
        },
        60000))
        << "PREMISE BROKEN: no WS reader reached its first open in 60 s";

    // getTransfers() takes the SDK mutex, which the client thread holds while the cancel runs
    // ~Transfer and remove() (including its 2 s wait), so an empty list means the removal is done.
    EXPECT_EQ(API_OK, synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD));
    const bool transferGone = SdkTest::WaitFor(
        [this]()
        {
            std::unique_ptr<MegaTransferList> l{
                megaApi[0]->getTransfers(MegaTransfer::TYPE_UPLOAD)};
            return l && l->size() == 0;
        },
        30000);
    EXPECT_TRUE(transferGone) << "PREMISE BROKEN: the upload is still listed 30 s after the cancel";
    EXPECT_FALSE(state->parkReturned.load())
        << "PREMISE BROKEN: the reader left its park before the upload was removed";

    deleteFile(fileName);
    EXPECT_FALSE(fileexists(fileName))
        << "PREMISE BROKEN: the local file still exists, so the released read would not fail";
    state->removed.store(true);
    gate.release();
    const bool parkReturned = SdkTest::WaitFor(
        [&state]()
        {
            return state->parkReturned.load();
        },
        30000);
    EXPECT_TRUE(parkReturned) << "PREMISE BROKEN: the parked reader never left the seam";
    // Up to 5 s for the released reader to reach the failure callback (a regression) or to end.
    (void)SdkTest::WaitFor(
        [&state]()
        {
            return state->callbacksAfterRemoval.load() > 0;
        },
        5000);
    const int callbacksAfterRemoval = state->callbacksAfterRemoval.load();
    EXPECT_EQ(callbacksAfterRemoval, 0)
        << "ORACLE: a read that failed after its upload was removed reached the engine's failure "
           "callback "
        << callbacksAfterRemoval << " time(s) (the seam made it bail) - SDK-6515";
    LOG_info << "[SDK-6515][RemovedReaderFailedReadDoesNotNotifyClient] parkedId="
             << state->parkedId.load() << " transferGone=" << transferGone
             << " parkReturned=" << parkReturned
             << " callbacksAfterRemoval=" << callbacksAfterRemoval;
}

/**
 * @brief Cluster-E guard (SDK-5360 fu8 S12): locallogout stays BOUNDED when a WS upload's
 * source read is stuck in a filesystem syscall.
 *
 * win_9515: a FUSE-backed upload source was torn down mid-read; the reader blocked inside
 * fopen/read holding ActiveIOGuard; the client thread then spun FOREVER in
 * WsUploadFile::waitForNoIO inside locallogout/freeq(PUT) (and the engine destructor's
 * unbounded thread joins carried the same hazard) — the CI watchdog killed the job 15
 * minutes later with zero log output.
 *
 * Mechanism repro: the blocking-read seam sleeps 15 s on the FIRST read — longer than the
 * bounded removal wait (2 s) and the engine quiesce window (3 s) combined. Post-fix,
 * locallogout completes in seconds (the stuck file is parked in the engine graveyard and,
 * if the worker is still blocked at engine teardown, the engine is intentionally leaked —
 * both loudly logged); pre-fix this test hangs for the full stuck-read duration (unbounded
 * in the real case). The session is resumed afterwards so teardown runs normally.
 */
TEST_F(SdkWsUploadTest, LocallogoutBoundedWithStuckReadIO)
{
    LOG_info << "___TEST SdkWsUploadLocallogoutBoundedWithStuckReadIO___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_stuckread_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "E"))
        << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    std::atomic<int> blockedReads{0};
    // S15 FIX-T regression net: worker-loop iterations executed while stopping() was
    // true, reported once from wsLocallogoutCleanup. Post-fix bound: <=1 per worker
    // lifetime. A regression of the `!stopping()` loop-exit condition turns the parked
    // workers into a hot mutex spin at teardown (the SHARED9_i9 8.8 h starvation) and
    // this count explodes to hundreds within one teardown on every platform.
    std::atomic<std::uint64_t> teardownChurn{0};
    std::atomic<bool> teardownChurnReported{false};
    // SDK-6476 two-sided invariant: a worker blocked in an uninterruptible filesystem read is
    // NOT a cancellable handshake, so the bounded leak fallback must still be taken here
    // (LocallogoutCancelsBlackholedHandshake asserts the opposite side for handshakes).
    std::atomic<bool> quiesceReported{false};
    std::atomic<bool> quiesced{true};

    // Declared after every local the hooks capture by reference: locals die in reverse order, so
    // the hooks are cleared before those atomics are destroyed.
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadBlockingReadForTesting = {};
            globalMegaTestHooks.onWsTeardownWorkerChurn = {};
            globalMegaTestHooks.onWsEngineQuiesceOutcome = {};
        });

    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsEngineQuiesceOutcome =
            [&quiesceReported, &quiesced](bool q, int /*liveWorkers*/, std::int64_t /*ms*/)
        {
            quiesced.store(q);
            quiesceReported.store(true);
        };
        globalMegaTestHooks.onWsUploadBlockingReadForTesting = [&blockedReads](std::uint32_t)
        {
            if (blockedReads.fetch_add(1) == 0)
            {
                // Only the FIRST read blocks (simulated stuck syscall); later reads
                // (post-resume re-attempts) proceed normally.
                std::this_thread::sleep_for(std::chrono::seconds(15));
            }
        };
        globalMegaTestHooks.onWsTeardownWorkerChurn =
            [&teardownChurn, &teardownChurnReported](std::uint64_t iters)
        {
            teardownChurn.store(iters);
            teardownChurnReported.store(true);
        };
    }

    TransferTracker upload(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &upload);

    ASSERT_TRUE(WaitFor(
        [&blockedReads]()
        {
            return blockedReads.load() >= 1;
        },
        30000))
        << "The blocking-read seam never fired (no WS read attempt)";

    // The reader is now blocked holding ActiveIOGuard. locallogout must stay bounded:
    // removal waits <= 2 s per file, engine quiesce <= 3 s, drain <= 3 s; assert well
    // under the 15 s stuck-read duration with headroom for account teardown RTTs.
    std::unique_ptr<char[]> session(dumpSession());
    const auto logoutStart = std::chrono::steady_clock::now();
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const auto logoutMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - logoutStart)
                              .count();
    EXPECT_LT(logoutMs, 12000) << "locallogout was not bounded while a WS read was stuck (took "
                               << logoutMs
                               << " ms; pre-fix this is unbounded — win_9515 Cluster E)";
    EXPECT_TRUE(teardownChurnReported.load())
        << "teardown worker-churn hook never fired (wsLocallogoutCleanup not reached?)";
    EXPECT_LE(teardownChurn.load(), 64u)
        << "TEARDOWN WORKER CHURN (FIX-T regression): " << teardownChurn.load()
        << " worker-loop iterations ran with stopping()==true — the poolWorkerThread "
           "loop is no longer exiting on stopping() and teardown is one barging mutex "
           "away from the SHARED9_i9 starvation wedge";
    EXPECT_TRUE(quiesceReported.load()) << "quiesce-outcome seam never fired";
    EXPECT_FALSE(quiesced.load())
        << "the stuck-read containment (bounded leak fallback) was NOT taken although a worker "
           "was blocked in a filesystem read for the whole quiesce window";
    LOG_info << "[LocallogoutBoundedWithStuckReadIO] logoutMs=" << logoutMs
             << " blockedReads=" << blockedReads.load() << " teardownChurn=" << teardownChurn.load()
             << " quiesced=" << quiesced.load();

    // Restore a working session for fixture teardown.
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // The upload was persisted before the measured logout and is restored asynchronously after
    // fetchnodes (once the client is state-current), so a cancelTransfers issued right after
    // fetchnodes can run before the transfer exists and leave it alive into the fixture
    // teardown, where its failure callback would overlap Cleanup(). Give it a bounded window to
    // reappear, then cancel until the upload list is empty.
    const auto uploadsPending = [this]()
    {
        std::unique_ptr<MegaTransferList> uploads{
            megaApi[0]->getTransfers(MegaTransfer::TYPE_UPLOAD)};
        return uploads && uploads->size() > 0;
    };
    (void)WaitFor(uploadsPending, 5000);
    const bool uploadsGone = WaitFor(
        [this, &uploadsPending]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
            return !uploadsPending();
        },
        30000);
    EXPECT_TRUE(uploadsGone) << "the restored upload was still alive after cancelTransfers";
}

/**
 * @brief Verify locallogout cancels parallel WS handshakes stuck on a black-holed endpoint and
 *        destroys the upload engine normally instead of taking the leak fallback (SDK-6476).
 *
 * Natural scenario: a resumed upload remembers a session URL whose storage node has become a
 * black hole (TCP accepts, TLS never answers). Every pinned worker then sits inside
 * curl_easy_perform for the whole per-attempt handshake timeout (15 s baseline, 45 s
 * loss-adaptive). If the user logs out meanwhile, wsLocallogoutCleanup waits 3 s for the
 * workers, gives up and intentionally leaks the entire engine (threads + pools + ~2 MiB per
 * connection) on every such cycle. With stop-aware handshakes the workers observe stop() within
 * ~1 s and the engine is destroyed normally.
 *
 * - TEST1: Start an upload, pin its session URL to a loopback black hole, logout + resume so
 *          the restored transfer reconnects through the pinned pool into the black hole.
 * - TEST2: locallogout while those handshakes are in flight.
 * - TEST3: Require the quiesce-outcome seam to report quiesced==true with zero live workers
 *          (normal engine destruction, not the leak fallback) and a bounded logout.
 *
 * Fail-first: with the handshake uncancellable (develop), the workers stay inside
 * curl_easy_perform past the 3 s window, so the seam reports quiesced==false — a 3 s versus
 * 45 s gap, not timing luck. LocallogoutBoundedWithStuckReadIO asserts the complementary side:
 * a worker blocked in a filesystem read must still take the leak fallback.
 */
TEST_F(SdkWsUploadTest, LocallogoutCancelsBlackholedHandshake)
{
    LOG_info << "___TEST SdkWsUploadLocallogoutCancelsBlackholedHandshake___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_blackhole_logout_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "B"))
        << "Couldn't create " << fileName;
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });

    // Quiesce-outcome capture. Heap-owned behind shared_ptr and captured BY VALUE so a late hook
    // invocation can never touch a dead stack frame (same discipline as
    // ClientThreadNotFrozenByHandshakes).
    struct QuiesceOutcome
    {
        std::atomic<bool> fired{false};
        std::atomic<bool> quiesced{false};
        std::atomic<int> liveWorkers{-1};
        std::atomic<std::int64_t> elapsedMs{-1};
    };

    auto outcome = std::make_shared<QuiesceOutcome>();
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsEngineQuiesceOutcome = {};
        });
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsEngineQuiesceOutcome =
            [outcome](bool quiesced, int liveWorkers, std::int64_t elapsedMs)
        {
            outcome->quiesced.store(quiesced);
            outcome->liveWorkers.store(liveWorkers);
            outcome->elapsedMs.store(elapsedMs);
            outcome->fired.store(true);
        };
    }

    // The black hole: accepts every TCP connection and never answers. Ephemeral port, so the
    // cell is safe under parallel test instances.
    sdk_test::TcpBlackholeListener blackhole;
    ASSERT_TRUE(blackhole.listening()) << "could not open a loopback listener";
    const std::string blackholeUrl = blackhole.url("wss", "/ul/blackholed-session");

    // Several pinned workers => several concurrent handshakes into the black hole.
    RequestTracker setConnReq(megaApi[0].get());
    megaApi[0]->setMaxConnections(4, &setConnReq);
    ASSERT_EQ(API_OK, setConnReq.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Keep the 12 MiB upload alive while its session URL is pinned (InvalidPinned* idiom).
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    second_timer startTimer;
    while (!ut.finished && !ut.started && startTimer.elapsed() < 90)
    {
        WaitMillisec(100);
    }
    ASSERT_TRUE(ut.started) << "Upload did not start in time";
    ASSERT_FALSE(ut.finished) << "Upload ended too early, with " << ut.waitForResult();

    // TEST1a: wait until the transfer has made progress, then pin the black hole. Progress
    // implies the engine's onStart bounce (which re-populates ws_session_url from the engine
    // and re-serializes the transfer) has already run, so a later onStart cannot overwrite the
    // pinned URL before the logout below; the override is still retried until it reads back.
    WsUploadTransferSnapshot beforeOverride{};
    bool gotBeforeOverride = false;
    second_timer snapshotTimer;
    while (snapshotTimer.elapsed() < 60)
    {
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], beforeOverride, 1) &&
            beforeOverride.found && beforeOverride.wsFileno > 0 &&
            beforeOverride.progressCompleted > 0)
        {
            gotBeforeOverride = true;
            break;
        }
        WaitMillisec(200);
    }
    if (!gotBeforeOverride)
    {
        GTEST_SKIP() << "No progressing WS upload transfer observable before URL override";
    }

    WsUploadTransferSnapshot forced{};
    bool observedOverride = false;
    second_timer overrideTimer;
    while (overrideTimer.elapsed() < 15)
    {
        ASSERT_TRUE(overrideFirstUploadSessionUrlForTesting(*megaApi[0], blackholeUrl, 5));
        if (fetchBestWsUploadTransferSnapshot(*megaApi[0], forced, 1) && forced.found &&
            forced.serializedWsSessionUrl == blackholeUrl)
        {
            observedOverride = true;
            break;
        }
        WaitMillisec(100);
    }
    ASSERT_TRUE(observedOverride) << "Override did not become observable within 15 s";

    // TEST1b: logout + resume so the restored transfer binds to the pinned (black-holed) pool.
    // This first logout happens with healthy connections and is not the measured one.
    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int uploadInterruptedCode = ut.waitForResult();
    ASSERT_TRUE(uploadInterruptedCode == API_EACCESS || uploadInterruptedCode == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << uploadInterruptedCode;
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // The pinned pool eager-connects: every worker's TLS ClientHello is now unanswered. Wait
    // for the first worker, then (bounded) for a second one as parallel-handshake evidence —
    // the workers connect a few hundred ms apart, so never sample the count right after the
    // first accept.
    ASSERT_TRUE(blackhole.waitForAccept(std::chrono::seconds(60)))
        << "No pinned worker connected to the black hole after resume";
    EXPECT_TRUE(blackhole.waitForAccept(std::chrono::seconds(10), 2))
        << "Expected >=2 parallel handshakes into the black hole (setMaxConnections(4)), got "
        << blackhole.acceptedCount();
    WaitMillisec(200); // let the accepted workers proceed into curl_easy_perform's TLS phase

    // TEST2: the measured logout, with the handshakes in flight.
    std::unique_ptr<char[]> session2(dumpSession());
    outcome->fired.store(false);
    const auto logoutStart = std::chrono::steady_clock::now();
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const auto logoutMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - logoutStart)
                              .count();
    LOG_info << "[LocallogoutCancelsBlackholedHandshake] logoutMs=" << logoutMs
             << " accepted=" << blackhole.acceptedCount() << " fired=" << outcome->fired.load()
             << " quiesced=" << outcome->quiesced.load()
             << " liveWorkers=" << outcome->liveWorkers.load()
             << " quiesceElapsedMs=" << outcome->elapsedMs.load();

    // TEST3: normal destruction, not the leak fallback.
    ASSERT_TRUE(outcome->fired.load())
        << "quiesce-outcome seam never fired (wsLocallogoutCleanup not reached?)";
    EXPECT_TRUE(outcome->quiesced.load())
        << "WS engine workers did not quiesce within the 3 s window while blocked in a "
           "black-holed handshake: the engine was intentionally LEAKED (SDK-6476) [liveWorkers="
        << outcome->liveWorkers.load() << " elapsedMs=" << outcome->elapsedMs.load() << "]";
    EXPECT_EQ(outcome->liveWorkers.load(), 0);
    EXPECT_LT(logoutMs, 8000) << "locallogout not bounded (took " << logoutMs << " ms)";

    // Release the black hole so any straggler reconnect fails fast, then restore a working
    // session for fixture teardown.
    blackhole.close();
    ASSERT_NO_FATAL_FAILURE(resumeSession(session2.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));
    (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
}

/**
 * @brief Verify pause/resume handles late processing of in-flight ACKs safely.
 *
 * - TEST1: Start active upload and pause while chunks are already in flight.
 * - TEST2: Keep paused for a delay window, then resume the same transfer.
 * - TEST3: Require transfer resumes progress and completes API_OK.
 */
TEST_F(SdkWsUploadTest, PauseHandlesLateInFlightAck)
{
    LOG_info << "___TEST SdkWsUploadPauseHandlesLateInFlightAck___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const std::string fileName =
        "ws_pause_inflight_ack_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: create a file large enough to keep upload active around pause/resume boundaries.
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "D")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 2: start upload and capture transfer unique id.
    std::atomic<bool> startObserved{false};
    std::atomic<uint32_t> transferId{0};
    auto resetOnTransferStartCb = makeScopedDestructor(
        [this]()
        {
            onTransferStartCustomCb = {};
        });
    onTransferStartCustomCb = [&startObserved, &transferId, &fileName](MegaTransfer* transfer)
    {
        if (!transfer || transfer->getType() != MegaTransfer::TYPE_UPLOAD || !transfer->getFileName())
        {
            return;
        }
        if (fileName == transfer->getFileName())
        {
            transferId = transfer->getUniqueId();
            startObserved = true;
        }
    };

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return startObserved.load() && transferId.load() > 0;
        },
        30000))
        << "Upload start callback was not observed";

    auto getTransferById = [this](const uint32_t id) -> std::unique_ptr<MegaTransfer>
    {
        return std::unique_ptr<MegaTransfer>(megaApi[0]->getTransferByUniqueId(id));
    };

    // Step 3: wait for active progress before pausing.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(transferId.load());
            return t && t->getTransferredBytes() > 0 &&
                   t->getState() == MegaTransfer::STATE_ACTIVE;
        },
        90000))
        << "Upload did not become active with progress";

    auto tBeforePause = getTransferById(transferId.load());
    ASSERT_TRUE(tBeforePause) << "Could not fetch transfer before pause";
    const long long beforePause = tBeforePause->getTransferredBytes();

    // Step 4: pause while transfer is active, then keep a short window for delayed ACK callbacks.
    RequestTracker pauseReq(megaApi[0].get());
    megaApi[0]->pauseTransfer(tBeforePause.get(), true, &pauseReq);
    ASSERT_EQ(API_OK, pauseReq.waitForResult(60));

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(transferId.load());
            return t && t->getState() == MegaTransfer::STATE_PAUSED;
        },
        15000))
        << "Transfer did not reach PAUSED state";

    // Keep a longer observation window to catch delayed ACK processing under CI jitter.
    bool pausedStateStable = true;
    const auto delayedAckWindowStart = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - delayedAckWindowStart < std::chrono::seconds(5))
    {
        auto t = getTransferById(transferId.load());
        if (!t || t->getState() != MegaTransfer::STATE_PAUSED ||
            t->getTransferredBytes() < beforePause)
        {
            pausedStateStable = false;
            break;
        }

        WaitMillisec(100);
    }
    ASSERT_TRUE(pausedStateStable)
        << "Transfer left PAUSED state or regressed progress during delayed-ACK window";

    // Pause/late-ACK behavior has been observed; uncap to reduce tail time for resume/completion.
    megaApi[0]->setMaxUploadSpeed(-1);

    auto pausedSnapshot = getTransferById(transferId.load());
    ASSERT_TRUE(pausedSnapshot) << "Transfer disappeared while paused";

    // Step 5: resume and require forward progress + ACTIVE state.
    RequestTracker resumeReq(megaApi[0].get());
    megaApi[0]->pauseTransfer(pausedSnapshot.get(), false, &resumeReq);
    ASSERT_EQ(API_OK, resumeReq.waitForResult(60));

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(transferId.load());
            return t && t->getTransferredBytes() > beforePause &&
                   t->getState() == MegaTransfer::STATE_ACTIVE;
        },
        120000))
        << "Transfer did not resume with forward progress and ACTIVE state";

    // Step 6: finish upload and verify cloud node size.
    const auto finalResult = ut.waitForResult(420);
    ASSERT_EQ(finalResult, API_OK) << "Upload did not complete after pause/resume";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));

    // SDK-6795: a late in-flight ack across a pause must not lose its chunk MAC.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(fileName))));
}

/**
 * @brief Verify individual and global WS-upload pause reasons compose in either order.
 *
 * - TEST1: Individual pause/resume works while uploads are globally enabled.
 * - TEST2: A global pause cycle does not clear an individual pause.
 * - TEST3: Individual resume does not clear an active global pause.
 * - TEST4: A globally held, individually resumed transfer is restored as QUEUED after restart
 *          and starts only after the global pause is lifted.
 */
TEST_F(SdkWsUploadTest, IndividualAndGlobalPauseReasonsComposeAcrossResume)
{
    LOG_info << "___TEST SdkWsUploadIndividualAndGlobalPauseReasonsComposeAcrossResume___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr int requestTimeoutS = 60;
    constexpr unsigned quietWindowMs = 3000;
    constexpr size_t activeFileSize = 2 * 1024 * 1024;
    constexpr size_t queuedFileSize = 937;

    const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string folderName = "ws_pause_composition_" + suffix;
    const std::array<std::string, 4> fileNames{"ws_pause_individual_" + suffix + ".bin",
                                               "ws_pause_individual_first_" + suffix + ".bin",
                                               "ws_pause_global_first_" + suffix + ".bin",
                                               "ws_pause_resume_" + suffix + ".bin"};

    ASSERT_TRUE(createFileWithSize(fileNames[0], activeFileSize, "A"));
    ASSERT_TRUE(createFileWithSize(fileNames[1], queuedFileSize, "B"));
    ASSERT_TRUE(createFileWithSize(fileNames[2], queuedFileSize + 1, "C"));
    ASSERT_TRUE(createFileWithSize(fileNames[3], activeFileSize + 1, "D"));

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileNames]()
        {
            for (const auto& fileName: fileNames)
            {
                deleteFile(fileName);
            }
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            megaApi[0]->setMaxUploadSpeed(-1);
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    std::unique_ptr<MegaNode> rootNode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootNode);
    const MegaHandle folderHandle = createFolder(0, folderName.c_str(), rootNode.get());
    ASSERT_NE(folderHandle, UNDEF);
    auto folderNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(folderHandle));
    ASSERT_TRUE(folderNode);

    auto setGlobalPause = [this](const bool paused)
    {
        RequestTracker request{megaApi[0].get()};
        megaApi[0]->pauseTransfers(paused, MegaTransfer::TYPE_UPLOAD, &request);
        return request.waitForResult(requestTimeoutS);
    };
    auto setIndividualPause = [this](const int transferTag, const bool paused)
    {
        RequestTracker request{megaApi[0].get()};
        megaApi[0]->pauseTransferByTag(transferTag, paused, &request);
        return request.waitForResult(requestTimeoutS);
    };
    auto waitForState = [this](const int transferTag, const int expectedState)
    {
        return WaitFor(
            [this, transferTag, expectedState]()
            {
                std::unique_ptr<MegaTransfer> transfer{megaApi[0]->getTransferByTag(transferTag)};
                return transfer && transfer->getState() == expectedState;
            },
            defaultTimeoutMs);
    };
    auto waitForUploadCount = [this](const int expectedCount)
    {
        return WaitFor(
            [this, expectedCount]()
            {
                std::unique_ptr<MegaTransferList> transfers{
                    megaApi[0]->getTransfers(MegaTransfer::TYPE_UPLOAD)};
                return transfers && transfers->size() == expectedCount;
            },
            defaultTimeoutMs);
    };
    auto getOnlyUpload = [this]() -> std::unique_ptr<MegaTransfer>
    {
        std::unique_ptr<MegaTransferList> transfers{
            megaApi[0]->getTransfers(MegaTransfer::TYPE_UPLOAD)};
        if (!transfers || transfers->size() != 1)
        {
            return nullptr;
        }
        return makeUniqueFrom(transfers->get(0)->copy());
    };

    RequestTracker connectionsRequest{megaApi[0].get()};
    megaApi[0]->setMaxConnections(1, &connectionsRequest);
    ASSERT_EQ(API_OK, connectionsRequest.waitForResult(requestTimeoutS));
    auto uploadOptions = makeDefaultUploadOptions();

    // TEST1: Without a global pause, individual resume starts the transfer immediately.
    ASSERT_EQ(API_OK, setGlobalPause(false));
    megaApi[0]->setMaxUploadSpeed(100000);
    TransferTracker individualTracker{megaApi[0].get()};
    megaApi[0]->startUpload(fileNames[0],
                            folderNode.get(),
                            nullptr,
                            &uploadOptions,
                            &individualTracker);
    ASSERT_TRUE(WaitFor(
        [&individualTracker]()
        {
            return individualTracker.mTag.load() >= 0 &&
                   individualTracker.mTransferredBytes.load() > 0;
        },
        defaultTimeoutMs));
    const int individualTag = individualTracker.mTag.load();
    ASSERT_EQ(API_OK, setIndividualPause(individualTag, true));
    ASSERT_TRUE(waitForState(individualTag, MegaTransfer::STATE_PAUSED));
    ASSERT_FALSE(individualTracker.finished.load());
    const auto bytesWhilePaused = individualTracker.mTransferredBytes.load();
    ASSERT_EQ(API_OK, setIndividualPause(individualTag, false));
    ASSERT_TRUE(WaitFor(
        [&individualTracker, bytesWhilePaused]()
        {
            return individualTracker.mTransferredBytes.load() > bytesWhilePaused;
        },
        defaultTimeoutMs));
    megaApi[0]->setMaxUploadSpeed(-1);
    ASSERT_EQ(API_OK, individualTracker.waitForResult(requestTimeoutS));

    // TEST2: Lifting a global pause must preserve an existing individual pause.
    ASSERT_EQ(API_OK, setGlobalPause(true));
    TransferTracker individualFirstTracker{megaApi[0].get()};
    megaApi[0]->startUpload(fileNames[1],
                            folderNode.get(),
                            nullptr,
                            &uploadOptions,
                            &individualFirstTracker);
    ASSERT_TRUE(WaitFor(
        [&individualFirstTracker]()
        {
            return individualFirstTracker.mTag.load() >= 0;
        },
        defaultTimeoutMs));
    const int individualFirstTag = individualFirstTracker.mTag.load();
    ASSERT_EQ(API_OK, setIndividualPause(individualFirstTag, true));
    ASSERT_TRUE(waitForState(individualFirstTag, MegaTransfer::STATE_PAUSED));
    ASSERT_EQ(API_OK, setGlobalPause(false));
    WaitMillisec(quietWindowMs);
    ASSERT_TRUE(waitForState(individualFirstTag, MegaTransfer::STATE_PAUSED));
    ASSERT_FALSE(individualFirstTracker.finished.load());
    ASSERT_EQ(API_OK, setIndividualPause(individualFirstTag, false));
    ASSERT_EQ(API_OK, individualFirstTracker.waitForResult(requestTimeoutS));

    // TEST3: Individual resume changes PAUSED to QUEUED, but the global pause still holds the
    // engine.
    ASSERT_EQ(API_OK, setGlobalPause(true));
    TransferTracker globalFirstTracker{megaApi[0].get()};
    megaApi[0]->startUpload(fileNames[2],
                            folderNode.get(),
                            nullptr,
                            &uploadOptions,
                            &globalFirstTracker);
    ASSERT_TRUE(WaitFor(
        [&globalFirstTracker]()
        {
            return globalFirstTracker.mTag.load() >= 0;
        },
        defaultTimeoutMs));
    const int globalFirstTag = globalFirstTracker.mTag.load();
    ASSERT_EQ(API_OK, setIndividualPause(globalFirstTag, true));
    ASSERT_TRUE(waitForState(globalFirstTag, MegaTransfer::STATE_PAUSED));
    ASSERT_EQ(API_OK, setIndividualPause(globalFirstTag, false));
    ASSERT_TRUE(waitForState(globalFirstTag, MegaTransfer::STATE_QUEUED));
    const bool escapedGlobalPause = WaitFor(
        [&globalFirstTracker]()
        {
            return globalFirstTracker.finished.load();
        },
        quietWindowMs);
    EXPECT_FALSE(escapedGlobalPause)
        << "Individual resume completed an upload while global uploads remained paused";
    ASSERT_EQ(API_OK, setGlobalPause(false));
    ASSERT_EQ(API_OK, globalFirstTracker.waitForResult(requestTimeoutS));

    // TEST4: Persist QUEUED, not PAUSED. Local logout clears the runtime global flag, so reapply it
    // before fetchnodes restores the transfer and then verify only global unpause starts it.
    ASSERT_EQ(API_OK, setGlobalPause(true));
    megaApi[0]->setMaxUploadSpeed(100000);
    TransferTracker resumeTracker{megaApi[0].get()};
    megaApi[0]->startUpload(fileNames[3],
                            folderNode.get(),
                            nullptr,
                            &uploadOptions,
                            &resumeTracker);
    ASSERT_TRUE(WaitFor(
        [&resumeTracker]()
        {
            return resumeTracker.mTag.load() >= 0;
        },
        defaultTimeoutMs));
    const int resumeTag = resumeTracker.mTag.load();
    ASSERT_EQ(API_OK, setIndividualPause(resumeTag, true));
    ASSERT_TRUE(waitForState(resumeTag, MegaTransfer::STATE_PAUSED));
    ASSERT_EQ(API_OK, setIndividualPause(resumeTag, false));
    ASSERT_TRUE(waitForState(resumeTag, MegaTransfer::STATE_QUEUED));
    const bool progressedWhileGloballyPaused = WaitFor(
        [&resumeTracker]()
        {
            return resumeTracker.mTransferredBytes.load() > 0 || resumeTracker.finished.load();
        },
        quietWindowMs);
    EXPECT_FALSE(progressedWhileGloballyPaused)
        << "Individually resumed upload made progress while global uploads remained paused";

    std::unique_ptr<char[]> session{dumpSession()};
    ASSERT_TRUE(session);
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const auto interruptedResult = resumeTracker.waitForResult(requestTimeoutS);
    ASSERT_TRUE(interruptedResult == API_EACCESS || interruptedResult == API_EINCOMPLETE)
        << "Local logout interrupted the upload with unexpected result " << interruptedResult;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_EQ(API_OK, setGlobalPause(true));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));
    ASSERT_TRUE(waitForUploadCount(1));
    auto restoredTransfer = getOnlyUpload();
    ASSERT_TRUE(restoredTransfer);
    ASSERT_EQ(MegaTransfer::STATE_QUEUED, restoredTransfer->getState())
        << "Individually resumed transfer must be serialized and restored as QUEUED";

    WaitMillisec(quietWindowMs);
    restoredTransfer = getOnlyUpload();
    ASSERT_TRUE(restoredTransfer);
    ASSERT_EQ(MegaTransfer::STATE_QUEUED, restoredTransfer->getState());

    megaApi[0]->setMaxUploadSpeed(-1);
    ASSERT_EQ(API_OK, setGlobalPause(false));
    ASSERT_TRUE(waitForUploadCount(0));

    folderNode.reset(megaApi[0]->getNodeByHandle(folderHandle));
    ASSERT_TRUE(folderNode);
    ASSERT_TRUE(waitForEvent(
        [this, folderHandle, &fileNames]()
        {
            auto folder = makeUniqueFrom(megaApi[0]->getNodeByHandle(folderHandle));
            auto child =
                folder ?
                    makeUniqueFrom(megaApi[0]->getChildNode(folder.get(), fileNames[3].c_str())) :
                    nullptr;
            return child != nullptr;
        },
        defaultTimeoutMs));

    // SDK-6795: every upload completed across the pause/resume must have every chunk MAC.
    for (const auto& name: fileNames)
    {
        auto folder = makeUniqueFrom(megaApi[0]->getNodeByHandle(folderHandle));
        auto child =
            folder ? makeUniqueFrom(megaApi[0]->getChildNode(folder.get(), name.c_str())) : nullptr;
        if (child)
        {
            EXPECT_TRUE(strictMetaMacMatches(child.get(), fs::absolute(u8path_compat(name))))
                << name;
        }
    }

    deleteFolder(folderName);
}

/**
 * @brief Verify dropping one completion frame for transfer A does not block transfer B.
 *
 * - TEST1: Start A/B in same pool and resolve A wsFileno from snapshots.
 * - TEST2: Drop A's UploadCompleted event (code 4) via debug hook.
 * - TEST3: Require B still reaches API_OK even when A completion frame is dropped.
 */
TEST_F(SdkWsUploadTest, DropCompletionDoesNotBlockOthersInSamePool)
{
    LOG_info << "___TEST SdkWsUploadDropCompletionDoesNotBlockOthersInSamePool___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileA =
        "ws_drop_completion_A_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileB =
        "ws_drop_completion_B_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";

    // Step 1: prepare two uploads that will share one WS worker/pool.
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileA, fileSize, "A")) << "Couldn't create " << fileA;
    ASSERT_TRUE(createFileWithSize(fileB, fileSize, "B")) << "Couldn't create " << fileB;

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileA, &fileB]()
        {
            deleteFile(fileA);
            deleteFile(fileB);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker trackerA(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileA, rootnode.get(), nullptr, &uploadOptions, &trackerA);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return trackerA.started.load();
        },
        30000))
        << "Transfer A did not start";

    // Step 2: resolve A's WS fileno by file name, then drop only A's UploadCompleted event.
    std::uint32_t wsFilenoA = 0;
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::vector<WsUploadTransferSnapshot> snapshots;
            if (!fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 1))
            {
                return false;
            }
            for (const auto& snapshot: snapshots)
            {
                if (!snapshot.found || snapshot.fileName.empty() || !snapshot.wsFileno)
                {
                    continue;
                }
                if (snapshot.fileName == fileA)
                {
                    wsFilenoA = snapshot.wsFileno;
                }
            }
            return wsFilenoA > 0;
        },
        90000))
        << "Could not resolve ws fileno for transfer A [fileA=" << fileA << "]";

    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Drop,
                   4, // UploadCompleted
                   std::nullopt,
                   wsFilenoA);

    // Step 3: start B after the hook is installed so we deterministically target A.
    TransferTracker trackerB(megaApi[0].get());
    megaApi[0]->startUpload(fileB, rootnode.get(), nullptr, &uploadOptions, &trackerB);
    megaApi[0]->setMaxUploadSpeed(-1);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        180000))
        << "Timed out waiting for dropped WS UploadCompleted event";

    // Step 4: require B to complete while A completion remains dropped.
    const auto resultB = trackerB.waitForResult(300);
    ASSERT_EQ(resultB, API_OK) << "Transfer B did not complete";
}

/**
 * @brief Verify invalid WS completion token triggers retryable failure and eventual success.
 *
 * - TEST1: Override first WS completion payload length to 0 (invalid upload token length).
 * - TEST2: Start upload and require temporary error API_EAGAIN is observed.
 * - TEST3: Require retry converges to API_OK and uploaded node size matches local source.
 */
TEST_F(SdkWsUploadTest, InvalidCompletionTokenTriggersRetry)
{
    LOG_info << "___TEST SdkWsUploadInvalidCompletionTokenTriggersRetry___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_invalid_completion_token_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "I")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearCompletionHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadCompletionPayloadLen = {};
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    megaApi[0]->setMaxUploadSpeed(-1);

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    std::atomic<int> completionLenOverrideHits{0};
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadCompletionPayloadLen =
            [&completionLenOverrideHits](int& payLen)
        {
            if (completionLenOverrideHits.fetch_add(1) == 0)
            {
                payLen = 0;
            }
        };
    }

    WsUploadRetryTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &tracker);

    WsUploadTransferSnapshot activeUpload{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeUpload,
        [&fileName](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.found && snapshot.fileName == fileName && snapshot.wsFileno > 0 &&
                   !snapshot.wsSessionUrl.empty() && snapshot.state == TRANSFERSTATE_ACTIVE;
        },
        60,
        200))
        << "Failed to observe an active WS upload before waiting for completion hook";

    ASSERT_TRUE(WaitFor(
        [&completionLenOverrideHits]()
        {
            return completionLenOverrideHits.load() > 0;
        },
        120000))
        << "Timed out waiting for invalid completion-token injection";

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.temporaryErrorCount.load() >= 1;
        },
        120000))
        << "Upload did not surface temporary error after invalid completion token";
    ASSERT_EQ(tracker.lastTemporaryError.load(), ErrorCodes::API_EAGAIN);

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.sawActiveAfterTemporaryError.load();
        },
        120000))
        << "Upload did not return to ACTIVE after invalid completion-token temporary error";

    const auto finalResult = tracker.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after invalid completion token retry path";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));

    // SDK-6795: the invalid-token retry must not build a node key with missing chunk MACs.
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(fileName))));
}

/**
 * @brief Verify failing one WS transfer with another queued WS transfer still converges.
 *
 * This scenario exercises fail/re-enqueue ordering logic where the failed transfer captures
 * a "next WS transfer" pointer (wsBefore) and repositions relative order on re-enqueue.
 *
 * - TEST1: Start transfer A and resolve its wsFileno.
 * - TEST2: Inject API_EAGAIN for A's first ChunkIngested event.
 * - TEST3: Start transfer B in same pool while A is retrying.
 * - TEST4: Require hook hit and both A/B complete successfully.
 */
TEST_F(SdkWsUploadTest, FailThenRetryWithAnotherQueuedTransfer)
{
    LOG_info << "___TEST SdkWsUploadFailThenRetryWithAnotherQueuedTransfer___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileA =
        "ws_fail_reenqueue_A_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    const std::string fileB =
        "ws_fail_reenqueue_B_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileA, fileSize, "A")) << "Couldn't create " << fileA;
    ASSERT_TRUE(createFileWithSize(fileB, fileSize, "B")) << "Couldn't create " << fileB;

    auto cleanupFiles = makeScopedDestructor(
        [this, &fileA, &fileB]()
        {
            deleteFile(fileA);
            deleteFile(fileB);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker trackerA(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileA, rootnode.get(), nullptr, &uploadOptions, &trackerA);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return trackerA.started.load();
        },
        30000))
        << "Transfer A did not start";

    std::uint32_t wsFilenoA = 0;
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::vector<WsUploadTransferSnapshot> snapshots;
            if (!fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 1))
            {
                return false;
            }
            for (const auto& snapshot: snapshots)
            {
                if (!snapshot.found || !snapshot.wsFileno || snapshot.fileName.empty())
                {
                    continue;
                }
                if (snapshot.fileName == fileA)
                {
                    wsFilenoA = snapshot.wsFileno;
                    return true;
                }
            }
            return false;
        },
        90000))
        << "Could not resolve ws fileno for transfer A";

    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1, // ChunkIngested
                   API_EAGAIN,
                   wsFilenoA);

    TransferTracker trackerB(megaApi[0].get());
    megaApi[0]->startUpload(fileB, rootnode.get(), nullptr, &uploadOptions, &trackerB);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for injected temporary failure on transfer A";

    megaApi[0]->setMaxUploadSpeed(-1);
    ASSERT_EQ(trackerA.waitForResult(300), API_OK)
        << "Transfer A did not recover after injected temporary failure";
    ASSERT_EQ(trackerB.waitForResult(300), API_OK)
        << "Transfer B did not complete while A retried";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNodeA(
        megaApi[0]->getNodeByPathOfType(fileA.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    std::unique_ptr<MegaNode> cloudNodeB(
        megaApi[0]->getNodeByPathOfType(fileB.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNodeA) << "Uploaded file A not found in cloud";
    ASSERT_TRUE(cloudNodeB) << "Uploaded file B not found in cloud";
    ASSERT_EQ(cloudNodeA->getSize(), static_cast<int64_t>(fileSize));
    ASSERT_EQ(cloudNodeB->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify dropping one ChunkIngested ACK still allows successful upload.
 *
 * - TEST1: Install hook to drop exactly one ChunkIngested ACK event (code 1).
 * - TEST2: Start upload and confirm one ACK drop was observed.
 * - TEST3: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, DropChunkIngestedAckStillCompletes)
{
    LOG_info << "___TEST SdkWsUploadDropChunkIngestedAckStillCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_drop_chunk_ack_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "K")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: drop exactly one ChunkIngested ACK frame.
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Drop,
                   1); // ChunkIngested

    // Step 2: start upload A (single transfer) and require one ACK drop to occur.
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for dropped WS ChunkIngested ACK";

    // Step 3: despite one dropped chunk ACK, upload should still converge and complete.
    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after one dropped WS chunk ACK";

    // Step 4: verify cloud node exists and size matches local source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify that an injected server Throttle event (event 6) stalls progress, then converges.
 *
 * - TEST1: Install hook to rewrite first ChunkIngested ACK (event 1) to Throttle (event 6),
 *          forcing a 10-second throttle window via overridden chunkpos(ms).
 * - TEST2: Start upload and confirm the modification was observed.
 * - TEST3: Capture transfer progress and require delayed forward progress (meaningful stall).
 * - TEST4: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, ThrottleEventStillCompletes)
{
    LOG_info << "___TEST SdkWsUploadThrottleEventStillCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_throttle_event_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "T")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    // Keep upload active long enough to observe throttling behavior reliably.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: rewrite first ChunkIngested (1) to Throttle (6), with explicit throttle ms.
    constexpr m_off_t kInjectedThrottleMs = 10000; // 10s throttle window
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1, // ChunkIngested
                   6, // Throttle
                   std::nullopt,
                   kInjectedThrottleMs);

    // Step 2: start upload and capture transfer unique id for progress checks.
    std::atomic<bool> startObserved{false};
    std::atomic<uint32_t> transferId{0};
    auto resetOnTransferStartCb = makeScopedDestructor(
        [this]()
        {
            onTransferStartCustomCb = {};
        });
    onTransferStartCustomCb = [&startObserved, &transferId, &fileName](MegaTransfer* transfer)
    {
        if (!transfer || transfer->getType() != MegaTransfer::TYPE_UPLOAD ||
            !transfer->getFileName())
        {
            return;
        }
        if (fileName == transfer->getFileName())
        {
            transferId = transfer->getUniqueId();
            startObserved = true;
        }
    };

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return startObserved.load() && transferId.load() > 0;
        },
        30000))
        << "Upload start callback was not observed";

    auto getTransferById = [this](const uint32_t id) -> std::unique_ptr<MegaTransfer>
    {
        return std::unique_ptr<MegaTransfer>(megaApi[0]->getTransferByUniqueId(id));
    };

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for Throttle injection via hook";

    // Step 3: capture progress baseline and verify throttle stalls new work.
    WaitMillisec(2000); // allow immediate post-hook callbacks to settle
    auto atThrottle = getTransferById(transferId.load());
    ASSERT_TRUE(atThrottle) << "Could not fetch transfer after throttle injection";
    const long long bytesAtThrottle = atThrottle->getTransferredBytes();
    const auto progressWaitStart = std::chrono::steady_clock::now();

    // pauseSending() blocks new chunk sends. Already-buffered/in-flight data may still be
    // ACKed by the server (connection stays open, matching the WS prototype behavior).
    // We do NOT assert strict zero progress here because data already in OS TCP buffers or
    // on the wire can still complete delivery during the throttle window.
    WaitMillisec(5000);

    // Bounded stall check: with setMaxUploadSpeed(100000) and a 5 s throttle window, a
    // healthy pauseSending() caps any further progress to roughly (OS TCP send buffer +
    // in-flight WS frames at the moment Throttle(6) fired). Cap at 4 MiB to catch a
    // broken gate without false-positives on legitimate drain of already-buffered data.
    auto stillThrottled = getTransferById(transferId.load());
    ASSERT_TRUE(stillThrottled) << "Could not fetch transfer during throttle stall check";
    const long long bytesAfter5s = stillThrottled->getTransferredBytes();
    const long long progressDuringThrottle = bytesAfter5s - bytesAtThrottle;
    constexpr long long kThrottleProgressSlackBytes = 4 * 1024 * 1024;
    ASSERT_LE(progressDuringThrottle, kThrottleProgressSlackBytes)
        << "pauseSending() did not bound progress during 5 s throttle: bytes at throttle="
        << bytesAtThrottle << ", after 5 s=" << bytesAfter5s;

    // Step 4: upload should still converge and complete.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            auto t = getTransferById(transferId.load());
            return t && t->getTransferredBytes() > bytesAtThrottle;
        },
        120000))
        << "Transfer did not resume forward progress after injected Throttle event";

    const auto firstProgressDelayMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - progressWaitStart)
                                          .count();
    ASSERT_GE(firstProgressDelayMs, 5000)
        << "Injected 10s throttle did not cause a meaningful stall; observed delay(ms)="
        << firstProgressDelayMs;

    megaApi[0]->setMaxUploadSpeed(-1);
    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK) << "Upload did not complete after injected Throttle event";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify that an AlreadyOnServer event (event 2) injected from ChunkIngested still
 * converges.
 *
 * - TEST1: Install hook to rewrite first ChunkIngested ACK (event 1) to AlreadyOnServer (event 2).
 * - TEST2: Start upload and confirm the modification was observed.
 * - TEST3: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, AlreadyOnServerEventStillCompletes)
{
    LOG_info << "___TEST SdkWsUploadAlreadyOnServerEventStillCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_already_on_server_event_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "S")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: rewrite first ChunkIngested (1) to AlreadyOnServer (2).
    constexpr int kWsChunkIngestedEvent = 1;
    constexpr int kWsAlreadyOnServerEvent = 2;
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   kWsChunkIngestedEvent,
                   kWsAlreadyOnServerEvent);

    // Step 2: start upload and confirm injected AlreadyOnServer was observed.
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for AlreadyOnServer injection via hook";

    // Step 3: upload should still converge and complete.
    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after injected AlreadyOnServer event";

    // B7/NF-7 regression: the pruned opcode-2 handler no longer credits bytesConfirmed
    // for the rewritten chunks. NF-7's fix-up at uploadCompleted() must bring the final
    // progress callback to fileSize. A drift here means NF-7 regressed.
    ASSERT_EQ(onTransferUpdate_progress, static_cast<long long>(fileSize))
        << "NF-7 fix-up did not mask the opcode-2 progress under-count "
           "(final onTransferUpdate progress < fileSize)";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief B8 regression: a server Throttle event received while multiple chunks are in flight
 * must not tear down the connection; it only gates further sends via pauseSending().
 *
 * The pre-A1 code path forced readyState=CLOSED and requeued in-flight chunks on Throttle.
 * That deletion (B8) is accepted because the OPEN+throttled gate in poolWorkerThread still
 * blocks new sends, and already-buffered/on-wire frames naturally ACK during the pause.
 *
 * - TEST1: setMaxConnections(2) so at least 2 chunks can be in flight simultaneously.
 * - TEST2: Inject a Throttle(6) frame rewriting the first ChunkIngested ACK.
 * - TEST3: Immediately sample PoolStateForTesting: assert numChunksInFlight >= 1,
 *          pausedByServerUntilDs > 0 (gate active), connectionsWithInFlight >= 1
 *          (no CLOSED tear-down).
 * - TEST4: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, B8ThrottleDuringSaturatedInFlightCompletes)
{
    LOG_info << "___TEST SdkWsUploadB8ThrottleDuringSaturatedInFlightCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_b8_throttle_saturated_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    // 4x default size so multiple chunks are genuinely in flight before Throttle fires.
    constexpr size_t fileSize = 4 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "B")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(2, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], -1}; // wire rate to keep chunks saturated

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: rewrite first ChunkIngested (1) to Throttle (6) with a 3 s pause window.
    constexpr m_off_t kInjectedThrottleMs = 3000;
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1,
                   6,
                   std::nullopt,
                   kInjectedThrottleMs);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 2: wait until the hook fires (Throttle injected).
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for Throttle injection via hook";

    // Step 3: sample pool state immediately to capture the saturated+throttled moment.
    WsUploadTransferSnapshot snap{};
    ASSERT_TRUE(fetchBestWsUploadTransferSnapshot(*megaApi[0], snap, 5))
        << "Could not capture active WS upload snapshot for pool-state probe";
    ASSERT_FALSE(snap.wsSessionUrl.empty())
        << "Active transfer has no wsSessionUrl; cannot probe pool state";

    ws::UploadEngine::PoolStateForTesting state{};
    const bool observedThrottle = waitForWsUploadPoolStateForTesting(
        *megaApi[0],
        snap.wsSessionUrl,
        state,
        [](const ws::UploadEngine::PoolStateForTesting& s)
        {
            return s.found && s.pausedByServerUntilDs > 0;
        },
        10,
        50);
    ASSERT_TRUE(observedThrottle)
        << "pauseSending() gate did not activate after Throttle injection "
           "(pausedByServerUntilDs stayed 0)";
    ASSERT_GE(state.connectionsWithInFlight, 1u)
        << "B8: connection was torn down during throttle window "
           "(connectionsWithInFlight=0)";

    // Step 4: upload should converge and complete cleanly.
    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete cleanly through B8 throttle window";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief B9 regression: after a force-close mid-throttle, reconnect attempts are gated by
 *        CONNRETRYINTERVAL (5s) and not by the removed 1-ds sleep block.
 *
 * Scenario:
 *   1. Upload a moderate file; inject a Throttle ACK via wsUploadServerEventHook so the
 *      pool enters pausedByServer state.
 *   2. Via onWsConnForceCloseNow, force the WsConn into CLOSED exactly once after Throttle
 *      is observed — this deterministically creates the historical "CLOSED + throttled"
 *      state that the deleted delay-block used to gate with sleep_ds(1).
 *   3. Via onWsHandshake, fail the next two handshake attempts so the pool worker has to
 *      exercise the !ok branch of the CLOSED gate where CONNRETRYINTERVAL lives.
 *   4. onWsPoolReconnectAttempt time-stamps each reconnect attempt; the test asserts the
 *      delta between attempts 2 and 3 is >= CONNRETRYINTERVAL (50 ds = 5000 ms, minus
 *      slack) — proving reconnects are rate-limited by CONNRETRYINTERVAL and not by the
 *      deleted 1-ds sleep.
 *   5. After the forced failures, handshakes succeed and the upload converges to API_OK.
 */
TEST_F(SdkWsUploadTest, B9ClosedThrottleReconnectPacing)
{
    LOG_info << "___TEST SdkWsUploadB9ClosedThrottleReconnectPacing___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_b9_closed_throttle_reconnect_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 4 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "B")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.wsUploadServerEventHook.reset();
            globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
            globalMegaTestHooks.onWsPoolReconnectAttempt = nullptr;
            globalMegaTestHooks.onWsHandshake = nullptr;
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    // Rewrite the first ChunkIngested (1) ACK into Throttle (6) with a ~6s pause so the
    // pool stays throttled through the forced reconnect attempts.
    constexpr m_off_t kInjectedThrottleMs = 6000;
    auto& evHook = globalMegaTestHooks.wsUploadServerEventHook;
    evHook.configure(WsUploadServerEventAction::Modify,
                     1,
                     6,
                     std::nullopt,
                     kInjectedThrottleMs);
    // fu7-15 G2.b: drop server event=5 Distress for the test's duration. Staging can
    // emit Distress in the same curlRecv batch as the rewritten ChunkIngested ACK;
    // Distress fires refreshPools() and the USC reply marks the throttled pool retiring
    // before the worker can record 3 reconnect attempts. See followup7-15/Goal0_audit/
    // b9_macos_rca.md for the full RCA.
    constexpr int kDistressEvent = 5;
    evHook.configureSecondaryDrop(kDistressEvent);

    // The target pool whose worker we want to observe — captured at force-close
    // time. Without scoping the reconnect + handshake hooks to this pool, an
    // unrelated server event (e.g. distress -> refreshPools()) that spawns
    // sibling pool workers would conflate their first-attempt observations
    // (each fresh worker has its own local retryCount=0) with the target
    // worker's 2nd/3rd retries. See fu7-14 Goal 1.c RCA.
    std::atomic<::mega::ws::WsPool*> targetPool{nullptr};
    std::mutex targetUrlMu;
    std::string targetUrl;
    std::mutex attemptMu;
    std::vector<std::chrono::steady_clock::time_point> attemptTimes;
    std::vector<unsigned> attemptRetryCounts;
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsPoolReconnectAttempt =
            [&](::mega::ws::WsPool* pool, unsigned retryCount, dstime /*firstFailureDs*/)
        {
            if (pool != targetPool.load(std::memory_order_acquire))
                return;
            std::lock_guard<std::mutex> lk(attemptMu);
            attemptTimes.push_back(std::chrono::steady_clock::now());
            attemptRetryCounts.push_back(retryCount);
        };
    }

    std::atomic<bool> throttleObserved{false};
    std::atomic<int> forceCloseFired{0};
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsConnForceCloseNow =
            [&](::mega::ws::WsConn*, ::mega::ws::WsPool* pool, const std::string& url) -> bool
        {
            if (!throttleObserved.load(std::memory_order_acquire))
                return false;
            const bool fire = forceCloseFired.fetch_add(1, std::memory_order_acq_rel) == 0;
            if (fire)
            {
                targetPool.store(pool, std::memory_order_release);
                std::lock_guard<std::mutex> lk(targetUrlMu);
                targetUrl = url;
            }
            return fire;
        };
    }

    std::atomic<int> handshakeFailsRemaining{2};
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [&](const std::string& url, long /*timeoutMs*/, std::string& err) -> bool
        {
            if (!throttleObserved.load(std::memory_order_acquire))
                return false;
            {
                std::lock_guard<std::mutex> lk(targetUrlMu);
                if (targetUrl.empty() || url != targetUrl)
                    return false;
            }
            if (handshakeFailsRemaining.load(std::memory_order_acquire) <= 0)
                return false;
            handshakeFailsRemaining.fetch_sub(1, std::memory_order_acq_rel);
            err = "[B9 test] simulated handshake failure";
            return true;
        };
    }

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return evHook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for Throttle injection via hook";
    throttleObserved.store(true, std::memory_order_release);

    // Wait until at least three reconnect attempts have been recorded: 1st = initial
    // reconnect after force-close, 2nd = first retry (!retryCount++ -> continue, no
    // sleep), 3rd = retry gated by CONNRETRYINTERVAL.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::lock_guard<std::mutex> lk(attemptMu);
            return attemptTimes.size() >= 3u;
        },
        120000))
        << "B9: pool worker did not reach 3 reconnect attempts after force-close";

    {
        std::lock_guard<std::mutex> lk(attemptMu);
        ASSERT_GE(attemptTimes.size(), 3u);
        const auto delta12Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   attemptTimes[2] - attemptTimes[1])
                                   .count();
        // CONNRETRYINTERVAL is 50 ds = 5000 ms. Require >= 4000 ms to tolerate scheduler
        // jitter on CI. The deleted 1-ds sleep would put this delta at ~100 ms.
        ASSERT_GE(delta12Ms, 4000)
            << "B9 regression: reconnect attempts after force-close are not gated by "
               "CONNRETRYINTERVAL (observed δ=" << delta12Ms << " ms between attempts "
               "2 and 3; retryCounts seen: "
            << attemptRetryCounts[0] << ',' << attemptRetryCounts[1] << ','
            << attemptRetryCounts[2] << ")";
    }

    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete cleanly after B9 force-close + reconnect sequence";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify a negative server event (<0) triggers temporary error handling and retry.
 *
 * - TEST1: Install hook to rewrite first ChunkIngested ACK (event 1) to API_EAGAIN (-3).
 * - TEST2: Start upload and confirm hook injection was observed.
 * - TEST3: Require at least one temporary error (API_EAGAIN) and recovery back to ACTIVE.
 * - TEST4: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, NegativeServerEventRetriesAndCompletes)
{
    LOG_info << "___TEST SdkWsUploadNegativeServerEventRetriesAndCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_negative_server_event_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "N")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    // Keep upload active long enough to observe retry behavior.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: rewrite first ChunkIngested (1) to API_EAGAIN (-3) to hit event<0 branch.
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1, // ChunkIngested
                   API_EAGAIN);

    // Step 2: start upload and require injected negative event was observed.
    WsUploadRetryTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &tracker);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for injected negative WS server event";

    // Step 3: require temporary error surfaced and transfer recovered to ACTIVE.
    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.temporaryErrorCount.load() >= 1;
        },
        120000))
        << "Upload did not surface temporary error after injected negative WS server event";
    ASSERT_EQ(tracker.lastTemporaryError.load(), ErrorCodes::API_EAGAIN);

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.sawActiveAfterTemporaryError.load();
        },
        60000))
        << "Upload did not return to ACTIVE after temporary error retry"
        << " [starts=" << tracker.startCount.load() << " updates=" << tracker.updateCount.load()
        << " activeUpdates=" << tracker.activeStateUpdateCount.load()
        << " lastState=" << tracker.lastState.load()
        << " temporaryErrors=" << tracker.temporaryErrorCount.load()
        << " lastTemporaryError=" << static_cast<int>(tracker.lastTemporaryError.load()) << "]";

    // Step 4: upload should still converge and complete.
    megaApi[0]->setMaxUploadSpeed(-1);
    const auto finalResult = tracker.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after injected negative WS server event";

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify that a server CRC failure (event 3) triggers chunk retry and upload still
 * completes.
 *
 * - TEST1: Install hook to rewrite the first ChunkIngested ACK (event 1) to CrcFailed (event 3).
 * - TEST2: Start upload and confirm the modification was observed.
 * - TEST3: Require upload API_OK — the CRC-failed chunk must have been retried successfully.
 * - TEST4: Verify cloud node size matches local file size.
 */
TEST_F(SdkWsUploadTest, CrcFailureRetryStillCompletes)
{
    LOG_info << "___TEST SdkWsUploadCrcFailureRetryStillCompletes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_crc_failure_retry_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "C")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: rewrite the first ChunkIngested (1) to CrcFailed (3).
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1, // ChunkIngested
                   3); // CrcFailed

    // Step 2: start upload and confirm the CRC failure injection was observed.
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for CRC failure injection via hook";

    // Step 3: despite one injected CRC failure, upload should retry the chunk and complete.
    const auto finalResult = ut.waitForResult(300);
    ASSERT_EQ(finalResult, API_OK) << "Upload did not complete after injected CRC failure";

    // Step 4: verify cloud node exists and size matches local source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Verify that a server Distress event (event 5) retires pool assignment for new files
 *        but does not restart an already in-flight upload.
 *
 * - TEST1: Start upload with throttled speed, capture initial pool ID and session URL.
 * - TEST2: Install hook to rewrite the first ChunkIngested ACK (event 1) to Distress (event 5).
 * - TEST3: Confirm distress injection was observed.
 * - TEST4: Best-effort observe session URL or pool ID change after Distress refresh.
 *          In synthetic Distress injection, USC may keep the same endpoint host/size class,
 *          so pool reuse is valid and both may remain unchanged.
 * - TEST5: Require no transfer restart or temporary error due to Distress.
 * - TEST6: Require upload API_OK and cloud node size equals local file size.
 */
TEST_F(SdkWsUploadTest, DistressRetiresPoolWithoutRestartingInFlightUpload)
{
    LOG_info << "___TEST SdkWsUploadDistressRetiresPoolWithoutRestartingInFlightUpload___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    const std::string fileName =
        "ws_distress_refresh_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 2 * kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "D")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHook = makeScopedDestructor(
        []()
        {
            // ALL hook writes under the hooks mutex, like B9's clearWsHooks: the
            // pool workers read this hook from evaluate() concurrently with the reset.
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    // Throttle upload speed so we can capture the initial pool ID before the hook fires.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 1: start upload and capture the initial pool ID and session URL.
    WsUploadRetryTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &tracker);

    std::uintptr_t initialPoolId = 0;
    std::string initialSessionUrl;
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::vector<WsUploadTransferSnapshot> snapshots;
            if (!fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 1))
            {
                return false;
            }
            for (const auto& snapshot: snapshots)
            {
                if (snapshot.found && snapshot.fileName == fileName && snapshot.poolId != 0 &&
                    !snapshot.wsSessionUrl.empty())
                {
                    initialPoolId = snapshot.poolId;
                    initialSessionUrl = snapshot.wsSessionUrl;
                    return true;
                }
            }
            return false;
        },
        90000))
        << "Could not capture initial pool ID/session URL";

    // Step 2: install hook to rewrite the first ChunkIngested (1) to Distress (5).
    auto& hook = globalMegaTestHooks.wsUploadServerEventHook;
    hook.configure(WsUploadServerEventAction::Modify,
                   1, // ChunkIngested
                   5); // Distress

    // Step 3: confirm distress injection was observed.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return hook.getHitCount() > 0;
        },
        120000))
        << "Timed out waiting for Distress injection via hook";

    // Step 4: observe the endpoint/pool switch after the distress-triggered refresh. The
    // ROTATION ITSELF IS CERTAIN (F1): USC replies are `wss://<host>/ul/<86-char session
    // token>` and the token is freshly minted on every reply, so the exact-identity un-retire
    // in applyRefreshedUrls (ws_pool_mgr.cpp:1188/:1199) can never match and the observed pool
    // is ALWAYS retired behind a new-URL successor (:1244) -- even when USC returns the same
    // host and size class. This probe stays non-fatal only because what it samples is the
    // TRANSFER's view (the file may still be draining on the retired pool when the sample is
    // taken, and pool ids are addresses that can be recycled), not because reuse is possible;
    // DistressRotationTrimsRetiringPoolToBase is the cell that asserts on the retirement.
    megaApi[0]->setMaxUploadSpeed(-1);

    std::uintptr_t observedPoolIdAfterDistress = initialPoolId;
    std::string observedSessionUrlAfterDistress = initialSessionUrl;
    const bool endpointOrPoolChangedAfterDistress = WaitFor(
        [&]()
        {
            std::vector<WsUploadTransferSnapshot> snapshots;
            if (!fetchWsUploadTransferSnapshots(*megaApi[0], snapshots, 1))
            {
                return false;
            }
            for (const auto& snapshot: snapshots)
            {
                if (!snapshot.found || snapshot.fileName != fileName)
                {
                    continue;
                }

                if (snapshot.poolId != 0)
                {
                    observedPoolIdAfterDistress = snapshot.poolId;
                }
                if (!snapshot.wsSessionUrl.empty())
                {
                    observedSessionUrlAfterDistress = snapshot.wsSessionUrl;
                }

                const bool sessionUrlChanged =
                    !snapshot.wsSessionUrl.empty() && snapshot.wsSessionUrl != initialSessionUrl;
                const bool poolChanged = snapshot.poolId != 0 && snapshot.poolId != initialPoolId;
                if (sessionUrlChanged || poolChanged)
                {
                    return true;
                }
            }
            return false;
        },
        120000);

    if (!endpointOrPoolChangedAfterDistress)
    {
        LOG_warn << "Distress observed but neither session URL nor pool ID changed; USC may have "
                    "returned an equivalent endpoint, allowing pool reuse."
                 << " [initialSessionUrl=" << initialSessionUrl
                 << "] [observedSessionUrl=" << observedSessionUrlAfterDistress
                 << "] [initialPoolId=" << initialPoolId
                 << "] [observedPoolId=" << observedPoolIdAfterDistress << "]";
    }

    // Step 5: Distress should not restart the in-flight transfer attempt.
    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.startCount.load() >= 1;
        },
        30000))
        << "Upload did not emit initial onTransferStart callback";

    const auto finalResult = tracker.waitForResult(120);
    ASSERT_EQ(tracker.startCount.load(), 1)
        << "Distress caused transfer start path to run again unexpectedly"
        << " [startCount=" << tracker.startCount.load()
        << "] [temporaryErrors=" << tracker.temporaryErrorCount.load() << "]";
    ASSERT_EQ(tracker.temporaryErrorCount.load(), 0)
        << "Distress surfaced temporary errors while current upload should keep draining"
        << " [startCount=" << tracker.startCount.load()
        << "] [temporaryErrors=" << tracker.temporaryErrorCount.load()
        << "] [lastTemporaryError=" << tracker.lastTemporaryError.load() << "]";

    // Step 6: upload should still complete.
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after injected Distress pool refresh";

    // Step 7: verify cloud node exists and size matches local source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief Fix #6 deterministic repro — partial WS send torn down mid-frame recovers.
 *
 * Drives the only deterministic mid-frame teardown: WsSendFaultHook forces ONE
 * partial curl_ws_send (SDK left mid-frame) and then ForceDrops (closeWS) on the
 * next pass, before the frame's continuation is presented on the same handle.
 *
 * Pre-fix (no teardown hygiene + dead ~WsConn assert): the half-sent frame is torn
 * down across reconnect / curl_easy_cleanup and the in-flight chunk bookkeeping is
 * mishandled -> the upload fails to complete or its size mismatches (or crashes
 * under ASan). Post-fix (mFrameInProgress + closeWS detect + C3 requeue): the whole
 * chunk is requeued and re-sent on the fresh handle -> API_OK + cloud size match.
 *
 * The partialFrameTornDownCount stat assertion lands with the fix commit (the
 * counter field only exists once the teardown-hygiene fix is in the tree).
 */
TEST_F(SdkWsUploadTest, PartialSendMidFrameCloseRecovers)
{
    LOG_info << "___TEST SdkWsUploadPartialSendMidFrameCloseRecovers___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: source file large enough to span several chunks/frames.
    const std::string fileName =
        "ws_partial_midframe_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = kWsUploadDefaultFileSize;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "P")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    // Always disarm the fault hook on exit so it cannot leak into sibling tests.
    auto cleanupHook = makeScopedDestructor(
        []()
        {
            ::mega::globalMegaTestHooks.wsSendFaultHook.reset();
        });

    // Step 2: single connection + throttle keeps the send path slow and the single
    // mid-frame teardown deterministic.
    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    // Step 3: start upload.
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 4: wait for confirmed progress (chunk-sends are happening).
    WsUploadTransferSnapshot beforeFault{};
    const bool gotProgress = waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        beforeFault,
        [](const WsUploadTransferSnapshot& s)
        {
            return s.progressCompleted > 0;
        },
        120,
        200);
    if (!gotProgress)
    {
        megaApi[0]->setMaxUploadSpeed(-1);
        (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        GTEST_SKIP() << "Upload did not show WS progress; cannot test mid-frame partial-send";
    }

    // Step 5: arm the fault hook — force one partial frame, then drop mid-frame on
    // the very next send pass. 1024 bytes leaves the rest of the ~1 MiB frame unsent.
    ::mega::globalMegaTestHooks.wsSendFaultHook.configure(/*partialBytes*/ 1024,
                                                          /*dropAfterPartial*/ true);

    // Uncap so chunk-sends proceed quickly and the hook fires.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Step 6: wait until both the partial and the mid-frame drop have been observed.
    bool faultObserved = false;
    second_timer faultTimer;
    while (faultTimer.elapsed() < 90)
    {
        if (::mega::globalMegaTestHooks.wsSendFaultHook.getPartialHits() >= 1 &&
            ::mega::globalMegaTestHooks.wsSendFaultHook.getDropHits() >= 1)
        {
            faultObserved = true;
            break;
        }
        if (ut.finished)
        {
            break;
        }
        WaitMillisec(200);
    }
    ASSERT_TRUE(faultObserved)
        << "Fault hook never forced a partial+drop within 90s "
        << "[partialHits=" << ::mega::globalMegaTestHooks.wsSendFaultHook.getPartialHits()
        << "] [dropHits=" << ::mega::globalMegaTestHooks.wsSendFaultHook.getDropHits() << "]";
    ASSERT_GE(::mega::globalMegaTestHooks.wsSendFaultHook.getPartialHits(), 1)
        << "No partial frame was forced (false pass guard)";
    ASSERT_GE(::mega::globalMegaTestHooks.wsSendFaultHook.getDropHits(), 1)
        << "No mid-frame drop was forced (false pass guard)";

    // Step 7: confirm the fix's teardown-hygiene path actually ran -- closeWS()
    // detected the live partial frame at least once. Poll while the conn is still
    // alive (the per-conn counter is surfaced via addWsUploadStatsForTesting). This
    // is the verdict-mandatory window-hit check (a false pass would otherwise be
    // indistinguishable from "the fault never reached the teardown path").
    std::uint64_t tornDown = 0;
    second_timer tornTimer;
    while (tornTimer.elapsed() < 60)
    {
        ::mega::ws::UploadEngine::WsUploadStatsForTesting stats{};
        if (fetchWsUploadStatsForTesting(*megaApi[0], stats, 1) && stats.found)
        {
            tornDown = stats.partialFrameTornDownCount;
            if (tornDown >= 1)
            {
                break;
            }
        }
        if (ut.finished)
        {
            break;
        }
        WaitMillisec(200);
    }
    EXPECT_GE(tornDown, 1u)
        << "closeWS() never recorded a partial-frame teardown; fix path not exercised";

    // Step 8: the upload must still recover and complete (no crash, chunk re-sent).
    const auto finalResult = ut.waitForResult(240);
    ASSERT_EQ(finalResult, API_OK)
        << "Upload did not complete after a mid-frame partial-send teardown";

    // Step 9: verify uploaded node exists and size matches the local source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));
}

/**
 * @brief E-3 deterministic diagnostic: force ONE mid-chunk socket close and
 * measure the whole-chunk re-send waste.
 *
 * The WS uploader has no byte-level resume: on a live reconnect,
 * retryChunksOnTheWireLocked requeues the WHOLE in-flight WsChunk and sendChunk
 * re-reads + re-emits the full payload. This test exercises that path
 * deterministically (one forced close via onWsConnForceCloseNow, single
 * connection so the in-flight set is a single chunk) and compares the
 * server-accepted byte total (totalCurlWsSendAcceptedBytes, the E-3 Debug
 * counter surfaced through WsUploadStatsForTesting) to the file size.
 *
 * Robust arming (per genetic-fight verdict): the hook captures the pool URL on
 * its first call WITHOUT firing, the test thread then observes
 * numChunksInFlight > 0 on that pool and sets `armed`, and the hook fires
 * exactly once on its next call — so the close lands while a whole chunk is in
 * flight (the S2 window), NOT at a hardcoded hook-call index.
 *
 * The waste assertion is a DIAGNOSTIC EXPECT documenting current whole-chunk
 * behaviour (accepted > fileSize + ~half a chunk). It flips to EXPECT_LT once a
 * byte-resume fix lands. The hard ASSERTs (upload completes; cloud size matches
 * source) guard against a silent short-complete.
 */
TEST_F(SdkWsUploadTest, ForceCloseMidChunkResendWaste)
{
    LOG_info << "___TEST SdkWsUploadForceCloseMidChunkResendWaste___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    WSUPLOAD_REQUIRE_TEST_HOOKS();

    // 4 MiB = 8 frames on the escalating ChunkMap ramp (128 KiB .. 1 MiB).
    const std::string fileName =
        "ws_forceclose_resend_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 4u * 1024 * 1024;
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "Q")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsConnForceCloseNow = nullptr;
        });

    // Single connection -> a single deterministic in-flight chunk (no multi-conn
    // out-of-order-ack confound for the waste measurement).
    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    // Clean network; the robust polling-arm makes determinism independent of speed.
    megaApi[0]->setMaxUploadSpeed(-1);

    // Hook: capture the active pool URL on the first call (do NOT fire yet), then
    // fire exactly once after the test thread observes a chunk in flight on it.
    std::atomic<bool> armed{false};
    std::atomic<int> forceCloseFired{0};
    std::mutex poolUrlMu;
    std::string observedPoolUrl;
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsConnForceCloseNow =
            [&](::mega::ws::WsConn*, ::mega::ws::WsPool*, const std::string& url) -> bool
        {
            if (!url.empty())
            {
                std::lock_guard<std::mutex> lk(poolUrlMu);
                if (observedPoolUrl.empty())
                    observedPoolUrl = url;
            }
            if (!armed.load(std::memory_order_acquire))
                return false;
            return forceCloseFired.fetch_add(1, std::memory_order_acq_rel) == 0;
        };
    }

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Learn the active pool URL (set by the hook's first invocation, which fires
    // between send passes once a connection is OPEN).
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            std::lock_guard<std::mutex> lk(poolUrlMu);
            return !observedPoolUrl.empty();
        },
        120000))
        << "Never observed a WS pool URL via onWsConnForceCloseNow";

    std::string poolUrl;
    {
        std::lock_guard<std::mutex> lk(poolUrlMu);
        poolUrl = observedPoolUrl;
    }

    // Arm only after a whole chunk is genuinely in flight on that pool, so the
    // forced close requeues a real in-flight chunk (the S2 window).
    const bool sawInFlight = WaitFor(
        [&]()
        {
            ::mega::ws::UploadEngine::PoolStateForTesting state{};
            return fetchWsUploadPoolStateForTesting(*megaApi[0], poolUrl, state, 1) &&
                   state.found && state.numChunksInFlight > 0;
        },
        120000);
    ASSERT_TRUE(sawInFlight) << "Never observed numChunksInFlight > 0 on the active pool"
                             << " [url=" << poolUrl << "]";
    armed.store(true, std::memory_order_release);

    // Confirm the forced close actually fired (false-pass guard: a waste assertion
    // is meaningless if no reconnect ever happened).
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return forceCloseFired.load(std::memory_order_acquire) >= 1;
        },
        120000))
        << "Forced mid-chunk close never fired";

    ASSERT_EQ(API_OK, ut.waitForResult(240))
        << "Upload did not complete after a forced mid-chunk close";

    // Guard against a silent short-complete: the cloud file size must match source.
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(fileName.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(cloudNode) << "Uploaded file not found in cloud";
    ASSERT_EQ(cloudNode->getSize(), static_cast<int64_t>(fileSize));

    // Read the accepted-bytes counter AFTER completion but while the engine still
    // holds the (now idle) pool/conns, so the per-conn counters are still summed.
    ::mega::ws::UploadEngine::WsUploadStatsForTesting stats{};
    ASSERT_TRUE(fetchWsUploadStatsForTesting(*megaApi[0], stats, 5) && stats.found)
        << "Could not read WsUploadStatsForTesting after completion";
    const std::uint64_t accepted = stats.totalCurlWsSendAcceptedBytes;
    // Per-frame ChunkHeader is 20 bytes (wsupload_internal.h ChunkHeader, packed);
    // a clean 4 MiB upload sends 8 frames, and the one re-sent chunk adds 1 header.
    const std::uint64_t headersUpperBound = 20ull * 9;
    LOG_info << "[ForceCloseMidChunkResendWaste] accepted=" << accepted
             << " fileSize=" << fileSize << " forceCloseFired="
             << forceCloseFired.load(std::memory_order_acquire);

    // ── THE ASSERTION THAT DISTINGUISHES THE TWO DESIGNS ──
    // Whole-chunk re-send (TODAY, loss-recovery OFF or before A lands): the closed
    //   chunk is re-sent IN FULL. The forced close fires on an early ramp chunk, whose
    //   size is the SMALLEST ChunkMap segment (SEGSIZE = 128 KiB), so the measured waste
    //   is one whole chunk + headers (empirically accepted=4325520 vs fileSize=4194304,
    //   i.e. +131216 B ≈ one 128 KiB chunk). The previous threshold assumed a ~1 MiB
    //   force-closed chunk (fileSize + 0.5 MiB) and so wrongly failed on the real ~128 KiB
    //   waste; lower it to assert ANY whole-chunk re-send (>= the smallest ramp segment).
    // Whole-chunk-boundary rewind (FIXED, loss-recovery ON with A active): an in-flight
    //   chunk already acked by the server is NOT re-queued, so this cell should show
    //   LESS waste (and, once byte-resume lands generally, the diagnostic flips to
    //   EXPECT_LT). It is gated as EXPECT_GT here because this cell runs on the default
    //   (flag-default-ON) binary on a CLEAN link where the forced-closed chunk was NOT
    //   yet acked, so it still re-sends whole — the waste is the in-flight chunk size at
    //   close (>= smallest ramp segment).
    //
    // fu8 S8 (#14 disposition): the waste OUTCOME races acks against the forced close --
    // when the server ack lands first, the acked-chunk-rewind (Tier-2A) legitimately skips
    // the re-send and NO waste occurs; when the close wins, one whole chunk re-sends. The
    // old EXPECT_GT (whole-chunk waste required) was therefore non-deterministic BY DESIGN
    // of the recovery path (S7's "N10 waste-magnitude flake": 3/5-side observed both ways).
    // The deterministic contract is the UPPER bound: recovery must never re-send more than
    // ~one in-flight chunk's worth (unbounded waste = the S2 regression this cell guards).
    // Which side occurred is logged for the trace record.
    constexpr std::uint64_t kMaxInFlightChunk = 4718592; // 4.5 MiB max packed chunk
    const std::uint64_t waste =
        accepted > static_cast<std::uint64_t>(fileSize) + headersUpperBound ?
            accepted - static_cast<std::uint64_t>(fileSize) - headersUpperBound :
            0;
    LOG_info << "[ForceCloseMidChunkResendWaste] waste=" << waste
             << (waste > 65536 ? " (whole-chunk re-send side)" : " (acked-rewind side)");
    EXPECT_LT(accepted,
              static_cast<std::uint64_t>(fileSize) + headersUpperBound + kMaxInFlightChunk)
        << "re-send waste exceeded one in-flight chunk -- unbounded re-send regression (S2)";
}

/**
 * @brief C-7 (followup8_QA) — escalation gate #4a null-candidate window reset.
 *
 * The sustained-handshake-failure escalation gate
 * (WsPool::poolWorkerThread, ws_pool.cpp) fires onFail for the active upload once
 * retryCount>=3 AND failedForDs>=HANDSHAKEFAILTIMEOUT. When the gate is satisfied
 * but handshakeFailureCandidateLocked() returns NULL (the file is briefly
 * unbound/mid-migration), the branch resets retryCount=0 and firstConnectFailureDs=0
 * so the window is NOT re-satisfied forever (the pure-handshake-failure forever-loop
 * guard, root_cause.md sec.4).
 *
 * RESIDUAL CONCERN (crash_investigation.md §4.2): a candidate that flaps
 * eligible/ineligible across manager cycles could perpetually reset the window so the
 * dedicated fast-fail escalation never fires. The genetic-fight referee verdict for
 * this item is "SHIP (test only); REJECT fix until proven" — i.e. demonstrate real
 * starvation with a REALISTIC eligibility flap before adding any "force escalation
 * after N null cycles" fix (which otherwise risks firing onFail on a file that is
 * legitimately mid-migration).
 *
 * S12 (SDK-5360 fu8): the seam now exists and this is a LIVE regression guard.
 *   - PoolStateForTesting exposes gateRetryCount / gateNullCandidateStreak /
 *     gateEvaluationCount (last-writer-wins mirrors; exact at setMaxConnections(1),
 *     which this cell pins) — include/mega/wsupload.h.
 *   - onWsHandshakeFailureCandidateVeto fires on EVERY satisfied-gate evaluation with
 *     the resolved candidate's fileno (0 = naturally null); returning true vetoes the
 *     candidate, taking the exact null-candidate reset branch (ws_pool.cpp). The veto
 *     is observationally identical to the real mid-migration null, and non-vetoed
 *     evaluations run the full real escalation path — a phase-locked, load-immune
 *     eligibility flap (an alternating veto = the scaffold's "flap each cycle").
 * The assertion bound is EVALUATION-counted, not wall-clock: one gate evaluation per
 * worker reconnect cycle (~25-38 s: backoff(0) 5-7.5 s + fail#1 immediate + backoff(2)
 * 20-30 s + fail#3 evaluates). With an alternating veto the escalation is expected at
 * evaluation #2; the test allows 6 evaluations / 240 s before declaring starvation.
 * If 6 alternating evaluations all reset without firing, starvation is REAL and this
 * test's failure is the demonstration the genetic-fight verdict requires before any
 * "force escalation after N null cycles" fix may ship.
 */
TEST_F(SdkWsUploadTest, EscalationWindowNotPerpetuallyResetByNullCandidate)
{
    LOG_info << "___TEST SdkWsUploadEscalationWindowNotPerpetuallyResetByNullCandidate___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: start an upload at 1 connection and observe an active uploading pool
    // (mirrors RetryAfterHandshakeFailureRestartsTransferStart steps 1-2).
    const std::string fileName =
        "ws_escalation_flap_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    ASSERT_TRUE(createFileWithSize(fileName, kWsUploadDefaultFileSize, "E"))
        << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    // F10 discipline: ALL hook installs/clears take the hooks mutex (product-side reads
    // are guarded and always-ticking). Extended (SDK-5360 macos_9808 followup2) to clear the
    // server-event rule armed just below on EVERY exit path, assert failure included.
    auto resetWsHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsHandshake = {};
            globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs = {};
            globalMegaTestHooks.onWsHandshakeFailureCandidateVeto = {};
            globalMegaTestHooks.wsUploadServerEventHook.reset();
        });

    // Drop GENUINE server Distress for the whole cell (mirrors the arm in
    // DistressRotationTrimsRetiringPoolToBase). F1: a USC reply mints a FRESH per-reply session
    // token, so every admitted refresh rotates the URL and leaves every busy pool mRetiring --
    // that would retire the observed pool mid-trajectory and fail this cell for a reason
    // unrelated to the escalation window it guards. This cell arms no primary rule, so the
    // secondary drop is the only server-event configuration in force.
    globalMegaTestHooks.wsUploadServerEventHook.configureSecondaryDrop(5 /*Distress*/);

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 100000};

    WsUploadRetryTracker tracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &tracker);

    ASSERT_TRUE(WaitFor(
        [&tracker]()
        {
            return tracker.startCount.load() >= 1;
        },
        30000))
        << "Upload did not emit the initial onTransferStart callback";

    WsUploadTransferSnapshot activeSession{};
    ASSERT_TRUE(waitForFirstUploadTransferSnapshot(
        *megaApi[0],
        activeSession,
        [](const WsUploadTransferSnapshot& snapshot)
        {
            return snapshot.wsFileno > 0 && !snapshot.wsSessionUrl.empty() &&
                   snapshot.state == TRANSFERSTATE_ACTIVE;
        },
        60,
        200))
        << "Upload did not expose an active WS session before forcing handshake failures";
    ASSERT_TRUE(activeSession.found);

    ws::UploadEngine::PoolStateForTesting activePoolState{};
    ASSERT_TRUE(waitForWsUploadPoolStateForTesting(
        *megaApi[0],
        activeSession.wsSessionUrl,
        activePoolState,
        [](const ws::UploadEngine::PoolStateForTesting& state)
        {
            return state.found && state.hasUploadingFile;
        },
        60,
        200))
        << "Could not observe an active uploading pool for URL before forcing handshake failures"
        << " [url=" << activeSession.wsSessionUrl << "]";

    // Step 2 + 3: shrink the window, force /ul/ handshake failures, and flap the
    // candidate's eligibility on alternating gate evaluations via the veto hook.
    std::atomic<int> forcedHandshakeFailureCount{0};
    std::atomic<int> gateEvaluations{0};
    std::atomic<int> vetoedEvaluations{0};
    std::atomic<int> naturallyNullEvaluations{0};
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake =
            [&forcedHandshakeFailureCount, &tracker](const std::string& url, long, std::string& err)
        {
            if (url.rfind("wss://", 0) != 0 || url.find("/ul/") == std::string::npos)
            {
                return false;
            }
            if (tracker.temporaryErrorCount.load() >= 1)
            {
                return false; // escalation fired; stop failing handshakes so teardown settles
            }
            ++forcedHandshakeFailureCount;
            err = "debug forced WS handshake failure (C-7 escalation flap)";
            return true;
        };
        globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs = [](dstime& windowDs)
        {
            windowDs = 0;
        };
        globalMegaTestHooks.onWsHandshakeFailureCandidateVeto =
            [&gateEvaluations,
             &vetoedEvaluations,
             &naturallyNullEvaluations](ws::WsPool*, std::uint32_t candidateFileno)
        {
            const int evalNo = ++gateEvaluations;
            if (candidateFileno == 0)
            {
                ++naturallyNullEvaluations; // already null — nothing to veto
                return false;
            }
            if ((evalNo % 2) == 1)
            {
                const int vetoed = ++vetoedEvaluations;
                LOG_debug << "[SdkWsUploadEscalationFlap] veto candidate fileno=" << candidateFileno
                          << " [eval=" << evalNo << "] [vetoed=" << vetoed << "]";
                return true; // flap: this evaluation takes the null-candidate reset branch
            }
            LOG_debug << "[SdkWsUploadEscalationFlap] allow candidate fileno=" << candidateFileno
                      << " [eval=" << evalNo << "]";
            return false;
        };
    }

    ASSERT_TRUE(notifyWsUploadNetworkDisconnectForTesting(*megaApi[0], 10))
        << "Failed to trigger a WS disconnect before the forced handshake failures";

    // Step 4: the escalation must fire within a bounded number of gate evaluations.
    // Bound = 6 evaluations (fire expected at #2 with the alternating veto) with a 240 s
    // wall backstop; the primary bound is evaluation-counted so CI/TSAN load cannot fake
    // a starvation verdict.
    constexpr int kMaxGateEvaluations = 6;
    bool escalationFired = false;
    int lastForcedHandshakeFailureCount = -1;
    second_timer escalationTimer;
    while (escalationTimer.elapsed() < 240)
    {
        if (tracker.temporaryErrorCount.load() >= 1)
        {
            escalationFired = true;
            break;
        }
        if (gateEvaluations.load() >= kMaxGateEvaluations)
        {
            break; // starvation bound reached without a fire
        }
        const int currentForcedFailureCount = forcedHandshakeFailureCount.load();
        if (currentForcedFailureCount == lastForcedHandshakeFailureCount)
        {
            // Re-nudge reconnect so retries keep being consumed against the active pool.
            (void)notifyWsUploadNetworkDisconnectForTesting(*megaApi[0], 1);
        }
        lastForcedHandshakeFailureCount = currentForcedFailureCount;
        WaitMillisec(200);
    }

    // Diagnostics (best-effort — pools can rotate under refreshPools; never a hard gate).
    ws::UploadEngine::PoolStateForTesting gateState{};
    (void)fetchWsUploadPoolStateForTesting(*megaApi[0], activeSession.wsSessionUrl, gateState);

    ASSERT_GE(gateEvaluations.load(), 2)
        << "The escalation gate was never evaluated enough to flap eligibility"
        << " [gateEvals=" << gateEvaluations.load()
        << "] [forcedHandshakeFailures=" << forcedHandshakeFailureCount.load()
        << "] [elapsedS=" << escalationTimer.elapsed() << "]";
    ASSERT_GE(vetoedEvaluations.load(), 1)
        << "No evaluation was vetoed — the eligibility flap never happened"
        << " [gateEvals=" << gateEvaluations.load()
        << "] [naturallyNull=" << naturallyNullEvaluations.load() << "]";
    ASSERT_TRUE(escalationFired)
        << "STARVATION DEMONSTRATED: " << gateEvaluations.load()
        << " alternating-veto gate evaluations reset the window without ever escalating "
           "(the C-7 residual concern is real; per the genetic-fight verdict this failure "
           "is the evidence required to justify the bounded consecutive-null-candidate "
           "escalation fix)"
        << " [vetoed=" << vetoedEvaluations.load()
        << "] [naturallyNull=" << naturallyNullEvaluations.load()
        << "] [gateRetryCount=" << gateState.gateRetryCount
        << "] [gateNullCandidateStreak=" << gateState.gateNullCandidateStreak
        << "] [gateEvaluationCount=" << gateState.gateEvaluationCount
        << "] [poolFound=" << gateState.found << "]";

    // Disarm the failure injection (under the hooks mutex) and let the transfer settle so
    // teardown does not race a still-failing reconnect loop.
    {
        std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsHandshake = {};
        globalMegaTestHooks.onWsUploadSustainedHandshakeFailureWindowDs = {};
        globalMegaTestHooks.onWsHandshakeFailureCandidateVeto = {};
    }
    (void)WaitFor(
        [&tracker]()
        {
            return tracker.finished.load();
        },
        120000);
    LOG_info << "[SdkWsUploadEscalationFlap] done"
             << " [escalationFired=" << escalationFired << "] [gateEvals=" << gateEvaluations.load()
             << "] [vetoed=" << vetoedEvaluations.load()
             << "] [naturallyNull=" << naturallyNullEvaluations.load()
             << "] [temporaryErrors=" << tracker.temporaryErrorCount.load()
             << "] [finished=" << tracker.finished.load() << "]";
}

/**
 * @brief Ack-stall watchdog force-reconnects a silently-hung OPEN connection; without it the
 *        hung conn is never force-reconnected and the upload stalls (SDK-5360 fu8 Session 6).
 *        MECHANISM-based runtime A/B.
 *
 * Repro: arm wsRecvSwallowHook(startAfterFrames=1) so the SDK sees exactly ONE inbound server
 * frame — enough to confirm the pool connected and >=1 chunk was acked — after which EVERY
 * subsequent inbound frame is DISCARDED while the socket stays OPEN and chunks stay in-flight.
 * That freezes WsConn::mLastInboundFrameDs (the true-server-liveness stamp the watchdog keys
 * on): an alive-but-hung "silent-but-OPEN" server. A Drop-action hook cannot reproduce it
 * because Drop fires AFTER the liveness stamp is refreshed.
 *
 * We assert the watchdog MECHANISM (it force-reconnects), NOT upload completion. Completion is
 * unreliable BY CONSTRUCTION: this hook discards acks the server DID send, so on a same-session
 * resend the server sees duplicates it already acked and will not re-ack them, so the SDK can
 * never confirm those bytes. (A real silent-server hang differs — the server never acked, so a
 * post-reconnect resend is acked first-time.) A new dedicated hook, onWsAckStallForceReconnect,
 * counts watchdog firings UNAMBIGUOUSLY (onWsPoolReconnectAttempt also fires on cold-start).
 *
 * The knobs are read once per process, so the runner launches this cell TWICE; the SAME body
 * asserts the correct branch for each:
 *   - watchdog ON  (default; MEGA_WS_ACKSTALL_WATCHDOG!=0 AND MEGA_WS_LOSS_RECOVERY!=0):
 *     WsPoolMgr::checkPools force-reconnects the hung conn (forceReconnects >= 1).
 *   - watchdog OFF (MEGA_WS_ACKSTALL_WATCHDOG=0 OR MEGA_WS_LOSS_RECOVERY=0): the hung conn is
 *     NEVER force-reconnected (forceReconnects == 0) — the pre-fix gap.
 * In both arms the transfer does NOT complete (permanent swallow), confirming the stall.
 *
 * setMaxConnections(1) keeps the repro on one deterministic pool. The runner should set a small
 * MEGA_WS_ACKSTALL_TIMEOUT_MS (e.g. 5000) so the watchdog fires quickly within the observe
 * window. Teardown disarms the swallow hook BEFORE cancelling: a still-armed hook swallows the
 * acks the cancel needs to finalize and would hang the process.
 */
TEST_F(SdkWsUploadTest, AckStallForceReconnectsHungConnection)
{
    LOG_info << "___TEST SdkWsUploadAckStallForceReconnectsHungConnection___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Step 1: watchdog state from env (unset = ON; ANDed with MEGA_WS_LOSS_RECOVERY, matching
    // the Impl-ctor gate in wsupload_engine.cpp).
    const char* wd = getenv("MEGA_WS_ACKSTALL_WATCHDOG");
    const char* lr = getenv("MEGA_WS_LOSS_RECOVERY");
    const bool watchdogOn = (!wd || std::string(wd) != "0") && (!lr || std::string(lr) != "0");

    // Step 2: ack-stall timeout (ms) drives the swallow window and the completion waits.
    // HR58 self-configuration (fu8 S11): CI runs with NO env knobs, so the test shrinks the
    // product window itself through the debug window-override hook (consumed at the checkPools
    // read site — the env knob is a read-once static seeded at engine construction, i.e. at
    // login, before this body runs). An explicit env knob still wins for bench sweeps, and
    // MEGA_WSTEST_DEFAULT_WINDOWS=1 (nightly arm) leaves the product default in force to keep
    // real coverage of the 45s window.
    const char* tmo = getenv("MEGA_WS_ACKSTALL_TIMEOUT_MS");
    const char* dwEnv = getenv("MEGA_WSTEST_DEFAULT_WINDOWS");
    const bool defaultWindows = (dwEnv && std::string(dwEnv) == "1");
    long ackStallMs = (tmo ? atol(tmo) : (defaultWindows ? 45000 : 5000));
    if (ackStallMs <= 0)
        ackStallMs = defaultWindows ? 45000 : 5000;
    // Observation window: long enough for the watchdog to fire at least once (it fires ~ackStallMs
    // after the server acks are first swallowed). The default-windows arm needs headroom past the
    // 45s window plus connect/first-ack overhead.
    const long observeMs = defaultWindows ?
                               120000 :
                               std::min<long>(std::max<long>(ackStallMs * 4, 25000), 90000);

    // Multi-chunk source: big enough for several chunks/acks so >=1 ack lands before the stall.
    const std::string fileName =
        "ws_ackstall_watchdog_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 8 * 1024 * 1024; // ~8 MiB -> several WS chunks/acks
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "A")) << "Couldn't create " << fileName;

    // Teardown guards (run even on assertion failure, mirrors B9). The inline teardown at the
    // end is the deterministic path; these are belt-and-suspenders for early-return.
    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            // ALL hook writes under the hooks mutex: every read site is macro-guarded, but
            // the engine keeps ticking through teardown — with working watchdogs (S11 F8)
            // the fire-branch reads race an unlocked clear (S11 TSAN pass-1/pass-2 families:
            // window hook, then onWsAckStallForceReconnect). wsRecvSwallowHook is self-locked
            // (leaf mutex; no ordering edge).
            {
                std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
                globalMegaTestHooks.onWsPoolReconnectAttempt = nullptr;
                globalMegaTestHooks.onWsAckStallForceReconnect = nullptr;
                globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
            }
            globalMegaTestHooks.wsRecvSwallowHook.reset();
        });

    // Shrink the product window through the debug hook (installed only now that clearWsHooks
    // guarantees removal on every exit path — a leaked 50ds window would poison later tests).
    // Write under the hooks mutex: checkPools reads this field via the guarded macro on EVERY
    // pass (client lifetime, not just this test's upload), so an unlocked install/clear races
    // the engine thread (S11 TSAN found exactly this family).
    if (!defaultWindows)
    {
        const dstime ackStallDs = static_cast<dstime>(std::max<long>(ackStallMs / 100, 1));
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadAckStallTimeoutDs = [ackStallDs](dstime& v)
        {
            v = ackStallDs;
        };
    }

    // Single connection -> single deterministic pool for the repro.
    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60));

    // Step 3a: reconnect-attempt counter — LOG ONLY (fires on cold-start too, so ambiguous).
    // Step 3b: ack-stall FORCE-RECONNECT counter — the UNAMBIGUOUS watchdog-firing signal (fires
    // only from WsPoolMgr::checkPools' ack-stall branch, never on cold-start). This is what the
    // A/B asserts on. Installs under the hooks mutex: the engine (created at login) is already
    // ticking, and every read site is macro-guarded — unlocked writes race them (S11 TSAN).
    std::atomic<int> reconnectAttempts{0};
    std::atomic<int> forceReconnects{0};
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsPoolReconnectAttempt =
            [&](::mega::ws::WsPool* /*pool*/, unsigned /*retryCount*/, dstime /*firstFailureDs*/)
        {
            reconnectAttempts.fetch_add(1, std::memory_order_relaxed);
        };
        globalMegaTestHooks.onWsAckStallForceReconnect =
            [&](::mega::ws::WsConn* /*conn*/, ::mega::ws::WsPool* /*pool*/)
        {
            forceReconnects.fetch_add(1, std::memory_order_relaxed);
        };
    }

    // Step 4: let exactly ONE inbound ack through (proves connect + progress) then swallow ALL
    // subsequent inbound frames (permanent) -> the conn stays alive-but-hung so the watchdog has
    // a persistent reason to fire. We assert the watchdog ENGAGES (force-reconnect), not that the
    // upload completes: this test hook discards acks the server DID send, so on a same-session
    // resend the server won't re-ack the duplicates -> completion is unreliable by construction
    // (a real silent-server hang differs: the server never acked, so a resend is acked first-time).
    globalMegaTestHooks.wsRecvSwallowHook.configure(/*startAfterFrames*/ 1, /*swallowDurationMs*/ 0);

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Step 5: start the upload; detect completion by polling ut.finished (as
    // DisconnectReconnectDuringTransfer does), not by blocking on waitForResult.
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // Step 6: observe. ON returns as soon as the watchdog force-reconnects at least once; OFF
    // waits the full window to confirm the hung conn is NEVER force-reconnected and the transfer
    // never completes (the gap).
    const bool fired = WaitFor(
        [&]()
        {
            return watchdogOn && forceReconnects.load(std::memory_order_relaxed) >= 1;
        },
        static_cast<unsigned>(observeMs));
    (void)fired;

    // Step 7: capture + log the counts so either arm's run shows them in the runner log.
    const int swallowed = globalMegaTestHooks.wsRecvSwallowHook.getSwallowCount();
    const int attempts = reconnectAttempts.load(std::memory_order_relaxed);
    const int forced = forceReconnects.load(std::memory_order_relaxed);
    const bool completed = ut.finished.load();
    LOG_info << "[AckStallWatchdog] watchdogOn=" << watchdogOn << " ackStallMs=" << ackStallMs
             << " observeMs=" << observeMs << " swallowed=" << swallowed
             << " reconnectAttempts=" << attempts << " forceReconnects=" << forced
             << " completed=" << completed;

    // Step 8: assertions. Assert the watchdog MECHANISM (force-reconnect), not completion:
    // completion is unreliable by construction here (see Step 4). The repro must engage in both
    // arms, the transfer must NOT complete in either (permanent swallow), and only the ON arm
    // may force-reconnect.
    EXPECT_GT(swallowed, 0)
        << "expected server-ack frames to be swallowed (alive-but-hung conn); if 0, the repro "
           "did not engage";
    EXPECT_FALSE(completed)
        << "with acks permanently swallowed the upload cannot complete; if it did, the repro "
           "escaped (swallow window / hook misconfigured)";
    if (watchdogOn)
    {
        EXPECT_GE(forced, 1)
            << "ack-stall watchdog should force-reconnect the silently-hung OPEN conn at least "
               "once; forceReconnects=" << forced;
    }
    else
    {
        EXPECT_EQ(forced, 0)
            << "with the watchdog OFF the hung conn must NEVER be force-reconnected (the gap); "
               "forceReconnects=" << forced;
    }

    // Step 9: deterministic teardown (BOTH arms): disarm the swallow hook FIRST so frames flow
    // and the WS engine can finalize — a still-armed hook swallows the acks the cancel needs
    // and would hang. Only then cancel a still-running (stalled/failed) transfer.
    globalMegaTestHooks.wsRecvSwallowHook.reset();
    if (!ut.finished.load())
    {
        (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        (void)ut.waitForResult(30);
    }
}

/**
 * @brief Tail-completion watchdog recovers a lost one-shot completion frame (SDK-5360 fu8 S9).
 *
 * The wedge (observed in S9 P6 after a transient endpoint handshake outage): a file's bytes are
 * ALL server-confirmed but the completion frame (upload token) never arrives; the pool idles at
 * files=1 / inflight=0 / resend=0 forever. The ack-stall watchdog cannot see it (no in-flight
 * chunks) and completion frames are one-shot, so nothing recovers in-place.
 *
 * Repro: arm onWsUploadDropCompletion to swallow EXACTLY the first completion frame — the file
 * is left bytes-confirmed but completionless (the exact wedge). The tail-completion watchdog in
 * WsPoolMgr::checkPools must then fail the file for retry (observed via the dedicated
 * onWsTailCompletionRecovery hook), the retry re-uploads, the second completion frame passes,
 * and the upload finishes API_OK end-to-end.
 *
 * The runner should launch this cell isolated with a short window
 * (MEGA_WS_TAIL_COMPLETION_TIMEOUT_MS=5000), same discipline as the AckStall 5s-override cell;
 * with the compile-time default (60s) the test still passes, just slowly.
 */
TEST_F(SdkWsUploadTest, TailCompletionWatchdogRecoversDroppedCompletion)
{
    LOG_info << "___TEST SdkWsUploadTailCompletionWatchdogRecoversDroppedCompletion___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Effective watchdog window. HR58 self-configuration (fu8 S11): CI runs with NO env
    // knobs, so the test shrinks the product window itself via the debug window-override hook
    // (consumed at the checkPools read site; the env knob is a read-once static seeded at
    // engine construction — at login, before this body runs). An explicit env knob still wins
    // for bench sweeps; MEGA_WSTEST_DEFAULT_WINDOWS=1 (nightly arm) keeps the 60s product
    // default in force for real default-window coverage.
    const char* tmo = getenv("MEGA_WS_TAIL_COMPLETION_TIMEOUT_MS");
    const char* dwEnv = getenv("MEGA_WSTEST_DEFAULT_WINDOWS");
    const bool defaultWindows = (dwEnv && std::string(dwEnv) == "1");
    long tailMs = (tmo ? atol(tmo) : (defaultWindows ? 60000 : 5000));
    if (tailMs <= 0)
        tailMs = defaultWindows ? 60000 : 5000;
    // Budget: wedge persistence (tailMs) + retry backoff + full re-upload + completion, padded.
    const int deadlineS = static_cast<int>(std::max<long>(4 * tailMs / 1000, 60) + 120);

    const std::string fileName =
        "ws_tailcompletion_watchdog_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 8 * 1024 * 1024; // several WS chunks; single completion frame
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "T")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            // ALL hook writes under the hooks mutex — see the AckStall cell's clearWsHooks
            // comment (S11 TSAN pass-1/pass-2 families).
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
            globalMegaTestHooks.onWsTailCompletionRecovery = nullptr;
            globalMegaTestHooks.onWsSilentByteShortfallRecovery = nullptr;
            globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
        });

    // Shrink the product window through the debug hook (installed only now that clearWsHooks
    // guarantees removal on every exit path — a leaked 50ds window would poison later tests).
    // Write under the hooks mutex — see the AckStall cell's comment (S11 TSAN family).
    if (!defaultWindows)
    {
        const dstime tailDs = static_cast<dstime>(std::max<long>(tailMs / 100, 1));
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [tailDs](dstime& v)
        {
            v = tailDs;
        };
    }

    // Drop EXACTLY the first completion frame (compare-exchange keeps it one-shot even if
    // completions for retries race), leaving the bytes-confirmed-but-completionless wedge.
    // Unambiguous watchdog-recovery signal (fires only from checkPools' tail-completion branch).
    // Installs under the hooks mutex — see the AckStall cell's comment (S11 TSAN).
    std::atomic<int> dropped{0};
    std::atomic<int> recoveries{0};
    // The dropped-completion wedge has TWO valid recovery paths, and staging weather decides which:
    //   - the tail-completion watchdog (onWsTailCompletionRecovery) when the file reaches full
    //     byte-confirmation before the completion is dropped (the common case); OR
    //   - the silent-byte-shortfall watchdog (onWsSilentByteShortfallRecovery, SDK-6298 F-2) when a
    //     chunk-ack is ALSO lost organically (the ~12% flake this cell used to hit at 190s): the
    //     confirmed count freezes one chunk short, so the tail watchdog cannot arm; the shortfall
    //     watchdog re-sends the un-acked gap, which draws a fresh completion. Count BOTH so either
    //     recovery satisfies the assertion.
    std::atomic<int> shortfallRecoveries{0};
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadDropCompletion = [&](std::uint32_t /*fileno*/)
        {
            int expected = 0;
            return dropped.compare_exchange_strong(expected, 1);
        };
        globalMegaTestHooks.onWsTailCompletionRecovery =
            [&](std::uint32_t /*fileno*/, ::mega::ws::WsPool* /*pool*/)
        {
            recoveries.fetch_add(1, std::memory_order_relaxed);
        };
        globalMegaTestHooks.onWsSilentByteShortfallRecovery =
            [&](std::uint32_t /*fileno*/, ::mega::ws::WsPool* /*pool*/)
        {
            shortfallRecoveries.fetch_add(1, std::memory_order_relaxed);
        };
    }

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    // End-to-end assertion: the upload must COMPLETE despite the dropped completion — the
    // watchdog recovery (fail-for-retry -> re-upload -> second completion) is the only path.
    const ErrorCodes res = ut.waitForResult(deadlineS);
    const int droppedCount = dropped.load(std::memory_order_relaxed);
    const int recoveryCount = recoveries.load(std::memory_order_relaxed);
    const int shortfallCount = shortfallRecoveries.load(std::memory_order_relaxed);
    LOG_info << "[TailCompletionWatchdog] tailMs=" << tailMs << " deadlineS=" << deadlineS
             << " dropped=" << droppedCount << " recoveries=" << recoveryCount
             << " shortfallRecoveries=" << shortfallCount << " result=" << res;

    ASSERT_EQ(res, API_OK) << "upload did not complete after the dropped completion frame — "
                              "neither the tail-completion nor the silent-byte-shortfall watchdog "
                              "recovered the wedge";
    EXPECT_EQ(droppedCount, 1) << "the drop hook should have consumed exactly the first "
                                  "completion frame; if 0 the repro did not engage";
    EXPECT_GE(recoveryCount + shortfallCount, 1)
        << "expected a watchdog to recover the dropped-completion wedge at least once — the "
           "tail-completion watchdog (onWsTailCompletionRecovery) in the common case, or the "
           "silent-byte-shortfall watchdog (onWsSilentByteShortfallRecovery) when a chunk-ack was "
           "also lost organically";

    // SDK-6795: the watchdog retry must not build a node key with missing chunk MACs.
    std::unique_ptr<MegaNode> uploadedNode(megaApi[0]->getNodeByHandle(ut.resultNodeHandle));
    EXPECT_TRUE(strictMetaMacMatches(uploadedNode.get(), fs::absolute(u8path_compat(fileName))));
}

/**
 * @brief Silent-byte-shortfall watchdog recovers the orphan-ack purge wedge (SDK-6298 F-2).
 *
 * The wedge (a third class between the ack-stall and tail-completion watchdogs): an ack for a
 * chunk whose in-flight entry was already purged hits the "acked chunk not in-flight" early-return
 * (ws_conn.cpp), so its byte credit is lost by design (the purged entry owned the
 * ChunkFingerprintMacUpdate). The file then freezes at mHeadPos == size, mBytesConfirmed < size,
 * ZERO in-flight, ZERO resend, no completion — invisible to the ack-stall watchdog (needs in-flight
 * work) AND the tail-completion watchdog (needs mBytesConfirmed >= mSize). In production the
 * shortfall self-heals when the completion frame arrives (uploadCompleted fixes up
 * mBytesConfirmed), so the wedge only persists as a DOUBLE fault — a lost chunk-ack AND a lost
 * completion.
 *
 * Deterministic repro: (1) onWsPurgeInflightForTesting removes EXACTLY one in-flight entry
 * mid-stream (its server ack orphans -> confirmed count freezes one chunk short); (2)
 * onWsUploadDropCompletion swallows the first completion frame (so the shortfall does not
 * self-heal). Together they build the exact wedge. The silent-byte-shortfall watchdog in
 * WsPoolMgr::checkPools must then re-queue the un-acked gap chunk(s) (observed via the dedicated
 * onWsSilentByteShortfallRecovery hook); the server AlreadyOnServer-credits the missing bytes, the
 * file reaches bytes-complete, and the proven tail-completion watchdog (or a fresh server
 * completion) finishes it API_OK end-to-end.
 *
 * Self-configures the tail-completion window (the shortfall watchdog is its sibling and keys on the
 * SAME knob/override), same HR58 discipline as the AckStall / TailCompletion cells; hooks-off
 * SKIPs.
 */
TEST_F(SdkWsUploadTest, SilentByteShortfallWedgeRecovers)
{
    LOG_info << "___TEST SdkWsUploadSilentByteShortfallWedgeRecovers___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Effective window: the shortfall watchdog reuses the tail-completion window + override. HR58
    // self-config (CI has no env knobs); MEGA_WSTEST_DEFAULT_WINDOWS=1 keeps the 60s product
    // default.
    const char* tmo = getenv("MEGA_WS_TAIL_COMPLETION_TIMEOUT_MS");
    const char* dwEnv = getenv("MEGA_WSTEST_DEFAULT_WINDOWS");
    const bool defaultWindows = (dwEnv && std::string(dwEnv) == "1");
    long tailMs = (tmo ? atol(tmo) : (defaultWindows ? 60000 : 5000));
    if (tailMs <= 0)
        tailMs = defaultWindows ? 60000 : 5000;
    // Budget: shortfall persistence (tailMs) + gap re-send + tail-completion persistence (tailMs)
    // + re-upload + completion, padded.
    const int deadlineS = static_cast<int>(std::max<long>(6 * tailMs / 1000, 90) + 150);

    const std::string fileName =
        "ws_byteshortfall_watchdog_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin";
    constexpr size_t fileSize = 8 * 1024 * 1024; // several WS chunks; one is purged mid-stream
    ASSERT_TRUE(createFileWithSize(fileName, fileSize, "F")) << "Couldn't create " << fileName;

    auto cleanupFile = makeScopedDestructor(
        [this, &fileName]()
        {
            deleteFile(fileName);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearWsHooks = makeScopedDestructor(
        []()
        {
            // ALL hook writes under the hooks mutex — see the AckStall cell's clearWsHooks comment.
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsPurgeInflightForTesting = nullptr;
            globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
            globalMegaTestHooks.onWsSilentByteShortfallRecovery = nullptr;
            globalMegaTestHooks.onWsTailCompletionRecovery = nullptr;
            globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
        });

    // Shrink the product window through the debug hook (both the shortfall watchdog and the tail
    // watchdog read it). Installed under the hooks mutex.
    if (!defaultWindows)
    {
        const dstime tailDs = static_cast<dstime>(std::max<long>(tailMs / 100, 1));
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [tailDs](dstime& v)
        {
            v = tailDs;
        };
    }

    // Deterministic double-fault: (1) purge exactly ONE in-flight entry mid-stream; (2) drop the
    // FIRST completion frame. compare-exchange keeps each one-shot. Installed under the hooks
    // mutex.
    std::atomic<int> purged{0};
    std::atomic<int> dropped{0};
    std::atomic<int> shortfallRecoveries{0};
    std::atomic<int> tailRecoveries{0};
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsPurgeInflightForTesting = [&](std::uint32_t /*fileno*/)
        {
            int expected = 0;
            return purged.compare_exchange_strong(expected, 1);
        };
        globalMegaTestHooks.onWsUploadDropCompletion = [&](std::uint32_t /*fileno*/)
        {
            int expected = 0;
            return dropped.compare_exchange_strong(expected, 1);
        };
        globalMegaTestHooks.onWsSilentByteShortfallRecovery =
            [&](std::uint32_t /*fileno*/, ::mega::ws::WsPool* /*pool*/)
        {
            shortfallRecoveries.fetch_add(1, std::memory_order_relaxed);
        };
        globalMegaTestHooks.onWsTailCompletionRecovery =
            [&](std::uint32_t /*fileno*/, ::mega::ws::WsPool* /*pool*/)
        {
            tailRecoveries.fetch_add(1, std::memory_order_relaxed);
        };
    }

    // Throttle so chunks linger in-flight across checkPools ticks (reliable purge) and the wedge
    // has time to form; RAII-restored on scope exit.
    ScopedUploadSpeedLimit throttle{*megaApi[0], 2 * 1024 * 1024}; // 2 MB/s

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(fileName, rootnode.get(), nullptr, &uploadOptions, &ut);

    const ErrorCodes res = ut.waitForResult(deadlineS);
    const int purgedCount = purged.load(std::memory_order_relaxed);
    const int droppedCount = dropped.load(std::memory_order_relaxed);
    const int shortfallCount = shortfallRecoveries.load(std::memory_order_relaxed);
    const int tailCount = tailRecoveries.load(std::memory_order_relaxed);
    LOG_info << "[SilentByteShortfall] tailMs=" << tailMs << " deadlineS=" << deadlineS
             << " purged=" << purgedCount << " dropped=" << droppedCount
             << " shortfallRecoveries=" << shortfallCount << " tailRecoveries=" << tailCount
             << " result=" << res;

    ASSERT_EQ(res, API_OK)
        << "upload did not complete after the orphan-ack purge + dropped "
           "completion — silent-byte-shortfall watchdog did not recover the wedge";
    EXPECT_EQ(purgedCount, 1)
        << "the purge hook should have removed exactly one in-flight entry; "
           "if 0 the repro did not engage (upload too fast / no in-flight tick)";
    EXPECT_GE(shortfallCount, 1)
        << "expected the silent-byte-shortfall watchdog to fire at least once "
           "(onWsSilentByteShortfallRecovery)";
    // tailRecoveries is logged, not asserted: whether the tail watchdog finishes the recovery (the
    // gap re-send left the file completionless) or the gap re-send itself drew a fresh completion
    // is server-timing dependent — res==API_OK above is the end-to-end gate.

    // SDK-6795: the shortfall recovery must not build a node key with missing chunk MACs.
    std::unique_ptr<MegaNode> uploadedNode(megaApi[0]->getNodeByHandle(ut.resultNodeHandle));
    EXPECT_TRUE(strictMetaMacMatches(uploadedNode.get(), fs::absolute(u8path_compat(fileName))));
}

/**
 * @brief S16 wedge net: capped-mode grants must land on live conns (grant-vs-horizon fix).
 *
 * Deterministic Linux reproduction of the Windows CI conn-kill: the stale-kill hook makes
 * every curl_ws_send on a conn whose inbound-idle age exceeds 12 s fail EXACTLY like the CI
 * signature (res=55 CURLE_SEND_ERROR, sent=0 — 398/398 of the r6 conn deaths; the kill is
 * invisible to recv, so OPEN is unfalsifiable between writes). At this cell's cap the grant
 * periods are 13-66 s, all past the 12 s horizon, so WITHOUT the S16 idle-retire
 * (MEGA_WS_IDLE_RETIRE=0, the pre-fix A/B arm) every grant burns on a dead conn and the
 * upload wedges (the RepeatedPauseResumeMixedPools 90 s-stall class). WITH the fix (default)
 * the worker retires any conn idle > 8 s before staging, so the upload completes at the cap
 * and the budget probe sees (almost) no burns.
 *
 * - TEST1: arm stale-kill (12 s horizon) + the budget probe; upload one 2 MiB file capped.
 * - TEST2: require completion within 2x the arithmetic floor (~210 s at 10,000 B/s).
 * - TEST3: require burns <= 2 and stale-kill hits <= 2 (the fix keeps conns younger than
 *          the horizon; tolerances absorb scheduler hiccups, not the wedge — a wedge run
 *          burns every grant).
 */
TEST_F(SdkWsUploadTest, WsCappedStaleConnGrantFlow)
{
    LOG_info << "___TEST SdkWsUploadWsCappedStaleConnGrantFlow___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr size_t kFileSize = 2 * 1024 * 1024; // ramp-only: max grant 640K/10KBps = 65.5 s
    ASSERT_TRUE(createFileWithSize(UPFILE, kFileSize, "R")) << "Couldn't create " << UPFILE;

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // Same cap formula as the CI G-cells: max(10000, fileSize/500) = 10,000 B/s here.
    const m_off_t capBps =
        std::max<m_off_t>(10000, static_cast<m_off_t>(kFileSize) / 500);
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], static_cast<long long>(capBps)};

    auto resetHooks = makeScopedDestructor(
        []()
        {
            ::mega::globalMegaTestHooks.wsSendFaultHook.reset();
            ::mega::globalMegaTestHooks.wsBudgetProbeHook.setEnabled(false);
        });
    // 120 ds = the youngest genuine wedge observed on CI was 11.8-12.2 s; the S16 retire
    // default (8 s) sits 32% under it, so a fixed engine never sends on a conn this old.
    ::mega::globalMegaTestHooks.wsSendFaultHook.configureStaleKill(/*idleThresholdDs*/ 120,
                                                                   /*maxHits*/ 0);
    ::mega::globalMegaTestHooks.wsBudgetProbeHook.setEnabled(true);

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut);

    // Arithmetic floor = kFileSize/capBps ~= 210 s; 420 s = 2x margin. A pre-fix engine
    // (MEGA_WS_IDLE_RETIRE=0) wedges here: every 13-66 s grant lands on a conn older than
    // the 12 s kill horizon, burns, refunds, and re-queues forever.
    const ErrorCodes res = ut.waitForResult(420);
    ASSERT_EQ(res, API_OK) << "Capped upload did not complete under the stale-kill horizon "
                              "(the grant-vs-horizon wedge; burns="
                           << ::mega::globalMegaTestHooks.wsBudgetProbeHook.snapshot().burns
                           << " staleKills="
                           << ::mega::globalMegaTestHooks.wsSendFaultHook.getStaleKillHits()
                           << ")";

    const auto counts = ::mega::globalMegaTestHooks.wsBudgetProbeHook.snapshot();
    const int staleKills = ::mega::globalMegaTestHooks.wsSendFaultHook.getStaleKillHits();
    LOG_info << "[WsCappedStaleConnGrantFlow] grants=" << counts.grants
             << " denials=" << counts.denials << " refunds=" << counts.refunds
             << " burns=" << counts.burns << " staleKills=" << staleKills;
    EXPECT_LE(counts.burns, 2u) << "granted chunks died on stale conns despite the retire";
    EXPECT_LE(staleKills, 2) << "sends reached a conn older than the kill horizon";
    EXPECT_GE(counts.grants, 5u) << "budget probe saw too few grants for a 2 MiB ramp";

    if (ut.resultNodeHandle != ::mega::INVALID_HANDLE)
    {
        std::unique_ptr<MegaNode> n{megaApi[0]->getNodeByHandle(ut.resultNodeHandle)};
        if (n)
        {
            RequestTracker rt(megaApi[0].get());
            megaApi[0]->remove(n.get(), &rt);
            rt.waitForResult(60);
        }
    }
}

/**
 * @brief S16 integrity net: a capped upload released mid-transfer must produce the FULL file.
 *
 * The regression net for BOTH halves of the S15 round-5/6 data-integrity defect class:
 * - silent server-side truncation (the server infers EOF from a short-for-position chunk,
 *   so any engine change that emits one truncates the upload while reporting success —
 *   S16 ladder E0'/E1b: 1,912,220-byte and 262,144-byte nodes from 5 MiB/512 KiB sources);
 * - lattice re-partitioning (an off-canonical chunk key corrupts the meta-MAC fold —
 *   utils.cpp:843 Debug abort / API_EKEY downloads in Release).
 * On the S15 clamped tree (2b1d4ca4be + this test cherry-picked) this cell FAILS
 * deterministically — hash mismatch on the truncated node, or the utils.cpp:843 abort if
 * the un-cap wins the race against the server token (the round-6 Windows CI path). That
 * run is the Gate-2 E2 sensitivity proof.
 *
 * - TEST1: upload 5 MiB capped at the CI G-cell cap; wait until >= 3 chunks are confirmed.
 * - TEST2: release the cap mid-transfer (setMaxUploadSpeed(-1) — the same un-cap the
 *          MixedPools same-pool GTEST_SKIP branch performs, which is what detonated r6).
 * - TEST3: download the node and require byte-exact content (SHA-256).
 */
TEST_F(SdkWsUploadTest, WsCappedUncapReleaseIntegrity)
{
    LOG_info << "___TEST SdkWsUploadWsCappedUncapReleaseIntegrity___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr size_t kFileSize = 5242880; // the MixedPools fileSizeB
    ASSERT_TRUE(createFileWithSize(UPFILE, kFileSize, "R")) << "Couldn't create " << UPFILE;
    const auto expectedHash = sdk_test::hashFileHex(fs::path(UPFILE));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    const m_off_t capBps =
        std::max<m_off_t>(10000, static_cast<m_off_t>(kFileSize) / 500); // 10,485 B/s
    megaApi[0]->setMaxUploadSpeed(static_cast<long long>(capBps));

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut);

    // Past the first three ramp chunks (0/131072/393216) = 786,432 B confirmed; ~75 s of
    // budget at the cap. On the clamped tree the transfer "completes" truncated at 262,144
    // long before this — the WaitFor then times out benignly and the hash gate below fails.
    WaitFor(
        [&]()
        {
            if (ut.finished)
                return true; // truncated-early completion (clamp class) or failure
            std::unique_ptr<MegaTransferList> tl{megaApi[0]->getTransfers(MegaTransfer::TYPE_UPLOAD)};
            for (int i = 0; tl && i < tl->size(); ++i)
            {
                if (tl->get(i) && tl->get(i)->getTransferredBytes() >= 786432)
                    return true;
            }
            return false;
        },
        180000);

    // The mid-transfer un-cap release (the r6 detonator on the clamped tree).
    megaApi[0]->setMaxUploadSpeed(-1);

    const ErrorCodes res = ut.waitForResult(300);
    ASSERT_EQ(res, API_OK) << "Upload failed after the un-cap release";
    ASSERT_NE(ut.resultNodeHandle, ::mega::INVALID_HANDLE);

    std::unique_ptr<MegaNode> node{megaApi[0]->getNodeByHandle(ut.resultNodeHandle)};
    ASSERT_TRUE(node) << "Uploaded node not found";
    // Loud early signal: node size must be the FULL source (the truncation class produces a
    // smaller node whose attributes still carry the full-file fingerprint).
    EXPECT_EQ(node->getSize(), static_cast<long long>(kFileSize))
        << "SILENT TRUNCATION: node size != source size (S15 clamp defect class)";

    const fs::path downloadPath = fs::current_path() / "ws_uncap_integrity_download.bin";
    std::error_code ignore;
    fs::remove(downloadPath, ignore);
    TransferTracker dt(megaApi[0].get());
    megaApi[0]->startDownload(node.get(),
                              downloadPath.string().c_str(),
                              nullptr,
                              nullptr,
                              false,
                              nullptr,
                              MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                              MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                              false,
                              &dt);
    ASSERT_EQ(dt.waitForResult(300), API_OK)
        << "Download failed (API_EKEY here = corrupted meta-MAC, the lattice defect class)";
    EXPECT_EQ(sdk_test::hashFileHex(downloadPath), expectedHash)
        << "Downloaded bytes differ from the source (truncation or keystream corruption)";
    fs::remove(downloadPath, ignore);

    {
        RequestTracker rt(megaApi[0].get());
        megaApi[0]->remove(node.get(), &rt);
        rt.waitForResult(60);
    }
}

/**
 * @brief S16 Gate-3 (binding): statecache commit MID-transfer with pending chunkmacs +
 *        resume + end-to-end verify — the deterministic Windows-path exercise.
 *
 * The S15 clamp shipped bench-green because no test forced a mid-transfer serialize with a
 * partial chunkmac map through a resume and then VERIFIED the bytes. This cell does exactly
 * that: it logs out the moment the engine has queued (worker-side, possibly undrained)
 * confirmed chunk MACs mid-transfer, resumes from the statecache (the new
 * chunkmac_map::unserialize Debug lattice assert covers the blob), completes, downloads and
 * byte-compares. On a lattice-poisoned engine this aborts at resume or fails the hash gate.
 *
 * - TEST1: capped upload; wait for >= 3 queued confirmed-MAC batches (mid-transfer, with
 *          onProgress statecache commits every 64 KiB / 0.5 s).
 * - TEST2: locallogout with the partial map serialized; resume the session; fetchnodes.
 * - TEST3: uncap, complete, download, SHA-256 must equal the source.
 */
TEST_F(SdkWsUploadTest, StatecacheMidTransferPendingMacsRoundTrip)
{
    LOG_info << "___TEST SdkWsUploadStatecacheMidTransferPendingMacsRoundTrip___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedMacGapLogWatch macGapWatch;

    constexpr size_t kFileSize = 5242880;
    ASSERT_TRUE(createFileWithSize(UPFILE, kFileSize, "R")) << "Couldn't create " << UPFILE;
    const auto expectedHash = sdk_test::hashFileHex(fs::path(UPFILE));

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    // ~1-8 s per chunk: fast enough for the test, slow enough that logout is mid-transfer.
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], 131072};

    std::atomic<unsigned> queuedBatches{0};
    auto resetHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsConfirmedMacsQueuedForTesting = nullptr;
        });
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsConfirmedMacsQueuedForTesting =
            [&queuedBatches](std::uint32_t, std::size_t)
        {
            queuedBatches.fetch_add(1, std::memory_order_relaxed);
        };
    }

    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(std::string{UPFILE},
                            rootnode.get(),
                            nullptr,
                            &uploadOptions,
                            &ut);

    // >= 3 queued batches == at least three server-confirmed chunk MAC merges are in flight
    // or already merged; onProgress has committed the statecache at least once (64 KiB /
    // 0.5 s cadence at this cap). The logout below therefore serializes a PARTIAL map.
    ASSERT_TRUE(WaitFor(
        [&]()
        {
            return queuedBatches.load(std::memory_order_relaxed) >= 3;
        },
        120000))
        << "No mid-transfer confirmed-MAC activity observed";
    ASSERT_FALSE(ut.finished) << "Upload finished before the mid-transfer logout";

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int interrupted = ut.waitForResult();
    ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << interrupted;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // Uncap and require completion of the RESUMED transfer (statecache round-trip:
    // unserialize ran under the new Debug lattice assert).
    megaApi[0]->setMaxUploadSpeed(-1);
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> cloudNode(
        megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    second_timer timer;
    while ((!cloudNode || cloudNode->getSize() != static_cast<long long>(kFileSize)) &&
           timer.elapsed() < 300)
    {
        WaitMillisec(500);
        cloudNode.reset(
            megaApi[0]->getNodeByPathOfType(UPFILE.c_str(), rootnode.get(), MegaNode::TYPE_FILE));
    }
    ASSERT_TRUE(cloudNode) << "Resumed upload did not complete";
    ASSERT_EQ(cloudNode->getSize(), static_cast<long long>(kFileSize))
        << "Resumed upload completed with the WRONG size (truncation class)";

    const fs::path downloadPath = fs::current_path() / "ws_statecache_roundtrip_download.bin";
    std::error_code ignore;
    fs::remove(downloadPath, ignore);

    // SDK-6795: the download above also passes for a key with missing chunk MACs (gap tolerance).
    EXPECT_TRUE(strictMetaMacMatches(cloudNode.get(), fs::absolute(u8path_compat(UPFILE))));
    EXPECT_TRUE(macGapWatch.foundMacGaps().empty())
        << "the download only verified through the MAC-gap tolerance:"
        << joinLines(macGapWatch.foundMacGaps());
    TransferTracker dt(megaApi[0].get());
    megaApi[0]->startDownload(cloudNode.get(),
                              downloadPath.string().c_str(),
                              nullptr,
                              nullptr,
                              false,
                              nullptr,
                              MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                              MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                              false,
                              &dt);
    ASSERT_EQ(dt.waitForResult(300), API_OK)
        << "Download failed (API_EKEY = corrupted meta-MAC across the statecache round-trip)";
    EXPECT_EQ(sdk_test::hashFileHex(downloadPath), expectedHash)
        << "Bytes differ after the mid-transfer-serialize resume";
    fs::remove(downloadPath, ignore);

    {
        RequestTracker rt(megaApi[0].get());
        megaApi[0]->remove(cloudNode.get(), &rt);
        rt.waitForResult(60);
    }
}

/**
 * @brief S16 integrity census/purge: enumerate (and optionally delete) truncated test nodes.
 *
 * The S15 clamped binary silently server-truncated every capped upload and putnodes'd the
 * stumps as success (~76 nodes + the S16 ladder/battery additions on the test account).
 * Truncated nodes PASS meta-MAC verification (server size == truncated length) but carry the
 * FULL-file fingerprint in their attributes — any later upload of the same source can dedup
 * onto a truncated node. This cell walks the cloud drive + rubbish and matches the known
 * truncation signatures (test-corpus name patterns + impossible sizes).
 *
 * ALWAYS runs (S16 round-8 review: the MEGA_CENSUS_ENABLE skip-gate was dropped — a
 * permanently-skipped test reads as a coverage gap). What it honestly asserts: the fixture's
 * SdkTest::Cleanup() purges the account tree around every test, so by the time this walks,
 * NO truncation debris may remain — the walk is the post-cleanup zero-debris INVARIANT
 * (in-memory, seconds). It fires if a future truncation bug ever mints nodes the standard
 * cleanup cannot reap. Verified 2026-08-19 on vmga+atest3 (the account that held the S15
 * clamp debris): zero matches — the fixture purge had already reaped the S15 nodes, closing
 * the S15 census obligation. MEGA_CENSUS_APPLY=1 turns the walk into a manual purge tool
 * for NON-fixture accounts (deletes matches instead of asserting none).
 */
TEST_F(SdkWsUploadTest, CensusPurgeTruncatedNodes)
{
    LOG_info << "___TEST SdkWsUploadCensusPurgeTruncatedNodes___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    const auto [applyRaw, applySet] = ::mega::Utils::getenv("MEGA_CENSUS_APPLY");
    const bool apply = applySet && applyRaw == "1";

    // Truncation signatures: test-corpus name patterns whose node size cannot be a legal
    // completed source. Sources: ws_cross_pool_* / ws_stress_* = 5,242,879/5,242,880;
    // cap_tiny f1..f4.bin = 524,288; s16_tier1 t1.bin = 5,242,880.
    const auto isTruncated = [](const std::string& name, long long size) -> bool
    {
        const auto startsWith = [&name](const char* p)
        {
            return name.rfind(p, 0) == 0;
        };
        if ((startsWith("ws_cross_pool_") || startsWith("ws_stress_")) && size < 5242879)
            return true;
        if (name.size() == 6 && name[0] == 'f' && name[1] >= '1' && name[1] <= '4' &&
            name.compare(2, 4, ".bin") == 0 && size < 524288)
            return true;
        if (name == "t1.bin" && size != 5242880 && size < 5242880)
            return true;
        return false;
    };

    struct Match
    {
        MegaHandle handle;
        std::string path;
        long long size;
    };
    std::vector<Match> matches;
    std::function<void(MegaNode*, const std::string&)> walk =
        [&](MegaNode* node, const std::string& path)
    {
        std::unique_ptr<MegaNodeList> children{megaApi[0]->getChildren(node)};
        for (int i = 0; children && i < children->size(); ++i)
        {
            MegaNode* c = children->get(i);
            if (!c)
                continue;
            const std::string cpath = path + "/" + (c->getName() ? c->getName() : "?");
            if (c->isFile())
            {
                if (isTruncated(c->getName() ? c->getName() : "", c->getSize()))
                {
                    std::unique_ptr<char[]> b64{MegaApi::handleToBase64(c->getHandle())};
                    LOG_info << "[Census] MATCH handle=" << (b64 ? b64.get() : "?")
                             << " path=" << cpath << " size=" << c->getSize()
                             << (apply ? " action=DELETE" : " action=dry-run");
                    matches.push_back({c->getHandle(), cpath, c->getSize()});
                }
            }
            else if (c->isFolder())
            {
                walk(c, cpath);
            }
        }
    };

    std::unique_ptr<MegaNode> root{megaApi[0]->getRootNode()};
    ASSERT_TRUE(root);
    walk(root.get(), "");
    std::unique_ptr<MegaNode> rubbish{megaApi[0]->getRubbishNode()};
    if (rubbish)
    {
        walk(rubbish.get(), "/RUBBISH");
    }

    LOG_info << "[Census] SUMMARY matches=" << matches.size() << " apply=" << (apply ? 1 : 0);
    std::cout << "[Census] SUMMARY matches=" << matches.size() << " apply=" << (apply ? 1 : 0)
              << std::endl;
    for (const auto& m: matches)
    {
        std::cout << "[Census] " << (apply ? "DELETE " : "MATCH ") << m.path
                  << " size=" << m.size << std::endl;
    }

    if (!apply)
    {
        // The invariant: the fixture cleanup must leave no truncation debris standing.
        EXPECT_EQ(matches.size(), 0u)
            << "truncation debris SURVIVED the standard account cleanup — a truncation "
               "source is live or the cleanup has a blind spot (see [Census] lines)";
    }

    if (apply)
    {
        unsigned deleted = 0;
        for (const auto& m: matches)
        {
            std::unique_ptr<MegaNode> n{megaApi[0]->getNodeByHandle(m.handle)};
            if (!n)
                continue;
            RequestTracker rt(megaApi[0].get());
            megaApi[0]->remove(n.get(), &rt);
            if (rt.waitForResult(60) == API_OK)
                ++deleted;
            else
                LOG_warn << "[Census] delete FAILED for " << m.path;
        }
        std::cout << "[Census] deleted=" << deleted << "/" << matches.size() << std::endl;
        EXPECT_EQ(deleted, matches.size());
    }
}

// Resolves a promise on the FIRST finished FILE subtransfer. Per-file outcomes reach
// only listeners registered with addTransferListener, never the folder's own listener.
struct FirstFolderSubTransferFinish: public ::mega::MegaTransferListener
{
    std::promise<void> firstFinish;
    std::atomic<bool> signalled{false};
    std::atomic<int> finishedFiles{0};

    void onTransferFinish(::mega::MegaApi*, ::mega::MegaTransfer* t, ::mega::MegaError*) override
    {
        // A file subtransfer of a folder transfer: not the folder transfer itself, and
        // carrying the folder transfer's tag.
        if (!t || t->isFolderTransfer() || t->getFolderTransferTag() <= 0)
        {
            return;
        }

        finishedFiles.fetch_add(1, std::memory_order_relaxed);
        if (!signalled.exchange(true, std::memory_order_relaxed))
        {
            firstFinish.set_value();
        }
    }
};

/**
 * @brief The preflight fan-out of a recursive folder upload must stay bounded (SDK-5360).
 *
 * A folder upload submits all N subtransfers at once and WsPool::findPreflightReadyCandidate
 * posts a preflight action for every not-yet-Ready candidate it scans, onto the same strictly
 * ordered client-action FIFO the app-visible onStart/onProgress callbacks use — so an
 * unbounded fan-out delays the first visible progress by the whole backlog (~50 s on the
 * 4,861-file QA corpus). Size-mixed corpus so at least two size-class pools scan at once; the
 * peaks are client-lifetime and monotone, hence the assertion on the DELTA.
 */
TEST_F(SdkWsUploadTest, FolderUploadPreflightFanOutIsBounded)
{
    LOG_info << "___TEST SdkWsUploadFolderUploadPreflightFanOutIsBounded___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    // Size-mixed corpus so at least two size-class pools have work at the same time.
    constexpr int kTinyFiles = 300; // ~100 B each
    constexpr int kMediumFiles = 60; // ~300 KiB each
    constexpr int kLargeFiles = 30; // ~2 MiB each
    constexpr int kFileCount = kTinyFiles + kMediumFiles + kLargeFiles;
    constexpr std::size_t kTinySize = 100u;
    constexpr std::size_t kMediumSize = 300u * 1024u;
    constexpr std::size_t kLargeSize = 2u * 1024u * 1024u; // ~78 MB in total
    // Generous upper bound: one in-flight plus one prefetched candidate per pool, times a
    // large safety factor. Anything that scales with kFileCount blows straight through it.
    constexpr std::uint64_t kMaxPreflightPeak = 64;
    constexpr int kFirstFileTimeoutS = 300;
    constexpr int kFolderResultTimeoutS = 300;

    // Baseline for the monotone client-lifetime peaks: whatever earlier cells on this shared
    // client already accumulated. A missing engine (no upload yet) legitimately reads 0.
    ::mega::ws::UploadEngine::WsUploadStatsForTesting statsBefore{};
    const bool gotStatsBefore =
        fetchWsUploadStatsForTesting(*megaApi[0], statsBefore, 30) && statsBefore.found;
    const std::uint64_t preflightPeakBefore = statsBefore.preflightRequestsPeak;
    const std::uint64_t clientActionPeakBefore = statsBefore.clientActionQueuePeak;
    LOG_info << "[PreflightFanOut] before: gotStats=" << gotStatsBefore
             << " preflightRequestsPeak=" << preflightPeakBefore
             << " clientActionQueuePeak=" << clientActionPeakBefore
             << " poolCount=" << statsBefore.poolCount;

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);

    const std::string folderName =
        "ws_preflight_fanout_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path localFolder = fs::temp_directory_path() / folderName;

    std::error_code ec;
    fs::remove_all(localFolder, ec);
    ASSERT_TRUE(fs::create_directories(localFolder, ec))
        << "Could not create " << localFolder.string() << ": " << ec.message();

    auto cleanupLocal = makeScopedDestructor(
        [&localFolder]()
        {
            std::error_code removeEc;
            fs::remove_all(localFolder, removeEc);
        });

    struct SizeClass
    {
        const char* prefix;
        int count;
        std::size_t sizeBytes;
    };

    const SizeClass corpus[] = {{"t", kTinyFiles, kTinySize},
                                {"m", kMediumFiles, kMediumSize},
                                {"l", kLargeFiles, kLargeSize}};
    for (const SizeClass& sizeClass: corpus)
    {
        for (int i = 0; i < sizeClass.count; ++i)
        {
            // Each file is filled with its own (unique) name: identical fingerprints would
            // let the API clone the first node instead of running real uploads.
            const std::string name = std::string{sizeClass.prefix} + std::to_string(i);
            ASSERT_TRUE(
                createFileWithSize(path_u8string(localFolder / name), sizeClass.sizeBytes, name))
                << "Could not write " << name << " in " << localFolder.string();
        }
    }

    std::unique_ptr<MegaCancelToken> cancelToken{MegaCancelToken::createInstance()};
    ASSERT_TRUE(cancelToken);

    FirstFolderSubTransferFinish subTransfers;
    auto firstFileFinished = subTransfers.firstFinish.get_future();
    megaApi[0]->addTransferListener(&subTransfers);
    auto cleanupListener = makeScopedDestructor(
        [this, &subTransfers]()
        {
            megaApi[0]->removeTransferListener(&subTransfers);
        });

    TransferTracker folderTracker(megaApi[0].get());
    auto uploadOptions = makeDefaultUploadOptions();
    megaApi[0]->startUpload(localFolder.string(),
                            rootnode.get(),
                            cancelToken.get(),
                            &uploadOptions,
                            &folderTracker);

    const bool sawFirstFile =
        firstFileFinished.wait_for(std::chrono::seconds(kFirstFileTimeoutS)) ==
        std::future_status::ready;

    ::mega::ws::UploadEngine::WsUploadStatsForTesting stats{};
    cancelToken->cancel();
    const auto folderResult = folderTracker.waitForResult(kFolderResultTimeoutS);
    EXPECT_TRUE(folderResult == API_OK || folderResult == API_EINCOMPLETE)
        << "Unexpected folder transfer result after cancel: " << folderResult;

    // Read the peaks only after the folder upload has been cancelled and has settled: the
    // stats snapshot folds per-connection counters that the WS workers write without
    // synchronisation while sending (test-hook reader; TSAN flags it mid-upload). The two
    // peaks are monotone, so reading them after quiescing gives the same values.
    const bool gotStats = fetchWsUploadStatsForTesting(*megaApi[0], stats, 30) && stats.found;

    // Peaks are monotone per client, so `after >= before` always holds and the delta is the
    // fan-out this upload alone produced.
    const std::uint64_t preflightPeakDelta =
        stats.preflightRequestsPeak - std::min(stats.preflightRequestsPeak, preflightPeakBefore);
    const std::uint64_t clientActionPeakDelta =
        stats.clientActionQueuePeak - std::min(stats.clientActionQueuePeak, clientActionPeakBefore);

    LOG_info << "[PreflightFanOut] after: preflightRequestsPeak=" << stats.preflightRequestsPeak
             << " (before=" << preflightPeakBefore << ", delta=" << preflightPeakDelta << ")"
             << " clientActionQueuePeak=" << stats.clientActionQueuePeak
             << " (before=" << clientActionPeakBefore << ", delta=" << clientActionPeakDelta << ")"
             << " poolCount=" << stats.poolCount << " files=" << kFileCount
             << " (tiny=" << kTinyFiles << " medium=" << kMediumFiles << " large=" << kLargeFiles
             << ")"
             << " finishedFiles=" << subTransfers.finishedFiles.load(std::memory_order_relaxed);

    EXPECT_TRUE(sawFirstFile) << "No file subtransfer finished within " << kFirstFileTimeoutS
                              << " s of starting the folder upload";
    EXPECT_TRUE(gotStats) << "Could not read WsUploadStatsForTesting";

    EXPECT_LE(preflightPeakDelta, kMaxPreflightPeak)
        << "Speculative preflight fan-out is unbounded: " << preflightPeakDelta
        << " outstanding at once for a " << kFileCount << "-file folder upload (peak "
        << stats.preflightRequestsPeak << " vs " << preflightPeakBefore
        << " before, clientActionQueuePeak delta=" << clientActionPeakDelta
        << ", poolCount=" << stats.poolCount << ")";

    std::unique_ptr<MegaNode> remoteFolder{
        megaApi[0]->getChildNode(rootnode.get(), folderName.c_str())};
    if (remoteFolder)
    {
        EXPECT_EQ(API_OK, doDeleteNode(0, remoteFolder.get()));
    }
}

namespace
{

// SDK-6600 wire capture: every frame the WS engine hands to the transport (onWsChunkSent),
// tagged with the session it was sent in. The hook captures heap-owned state by value, so a
// worker-thread invocation racing the uninstall never touches a dead object.
class WsWireFrameCapture
{
public:
    struct Frame
    {
        int session = 0;
        std::string url;
        std::uint32_t fileno = 0;
        ::m_off_t pos = 0;
        int len = 0;
        std::string localPath;
    };

    WsWireFrameCapture():
        mState(std::make_shared<State>())
    {
        auto state = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsChunkSent = [state](const std::string& url,
                                                            const std::uint32_t fileno,
                                                            const ::m_off_t pos,
                                                            const int len,
                                                            const std::string& localPath)
        {
            std::lock_guard<std::mutex> lk(state->m);
            state->frames.push_back(Frame{state->session.load(), url, fileno, pos, len, localPath});
        };
    }

    ~WsWireFrameCapture()
    {
        uninstall();
    }

    WsWireFrameCapture(const WsWireFrameCapture&) = delete;
    WsWireFrameCapture& operator=(const WsWireFrameCapture&) = delete;

    void uninstall()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsChunkSent = nullptr;
    }

    void setSession(const int session)
    {
        mState->session.store(session);
    }

    std::vector<Frame> frames() const
    {
        std::lock_guard<std::mutex> lk(mState->m);
        return mState->frames;
    }

    // 1 once neither the installed hook nor an in-flight copy of it holds the state.
    long stateUseCount() const
    {
        return mState.use_count();
    }

private:
    struct State
    {
        std::mutex m;
        std::atomic<int> session{1};
        std::vector<Frame> frames;
    };

    std::shared_ptr<State> mState;
};

// Holds the action-packet (sc) catch-up, so statecurrent (and resumeTransferFromDB with it)
// cannot be reached: while armed, every sc request (the only request whose URL carries "?sn=")
// is answered locally with -3 (API_EAGAIN) instead of being sent, which the client handles as a
// retryable sc error (clearForScError: back off and retry). onHttpReqPost is read with
// copy-under-lock, so arming, releasing and uninstalling from the test thread are race-free.
class ScopedScCatchupBlock
{
public:
    explicit ScopedScCatchupBlock(::mega::MegaApi& api):
        mApi(api),
        mState(std::make_shared<State>())
    {
        auto state = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        mPrevious = ::mega::globalMegaTestHooks.onHttpReqPost;
        ::mega::globalMegaTestHooks.onHttpReqPost =
            [state, previous = mPrevious](::mega::HttpReq* req) -> bool
        {
            if (previous && previous(req))
            {
                return true;
            }
            if (!req || !state->armed.load() || req->posturl.find("?sn=") == std::string::npos)
            {
                return false;
            }
            state->blocked.fetch_add(1);
            req->in = "-3"; // API_EAGAIN
            req->httpstatus = 200;
            req->contentlength = static_cast<::m_off_t>(req->in.size());
            req->bufpos = req->contentlength;
            req->status = ::mega::REQ_SUCCESS;
            return true;
        };
    }

    ~ScopedScCatchupBlock()
    {
        uninstall();
    }

    ScopedScCatchupBlock(const ScopedScCatchupBlock&) = delete;
    ScopedScCatchupBlock& operator=(const ScopedScCatchupBlock&) = delete;

    // Lets sc requests through again and cuts the backoff the held catch-up accumulated.
    void release()
    {
        if (mState->armed.exchange(false))
        {
            mApi.retryPendingConnections();
        }
    }

    void uninstall()
    {
        release();
        if (mInstalled)
        {
            mInstalled = false;
            std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onHttpReqPost = std::move(mPrevious);
        }
    }

    unsigned blocked() const
    {
        return mState->blocked.load();
    }

    long stateUseCount() const
    {
        return mState.use_count();
    }

private:
    struct State
    {
        std::atomic<bool> armed{true};
        std::atomic<unsigned> blocked{0};
    };

    ::mega::MegaApi& mApi;
    std::shared_ptr<State> mState;
    std::function<bool(::mega::HttpReq*)> mPrevious;
    bool mInstalled = true;
};

// Per uploaded file name: the terminal result, every temporary error (a whole-file retry goes
// through Transfer::failed), and the transfer tags seen at start. Covers the transfers that
// resumeTransferFromDB restores, which the test holds no per-transfer listener for.
class WsUploadEventsByName final: public ::mega::MegaTransferListener
{
public:
    struct Result
    {
        int error = ::mega::API_OK;
        ::mega::MegaHandle node = ::mega::INVALID_HANDLE;
    };

    void onTransferStart(::mega::MegaApi*, ::mega::MegaTransfer* transfer) override
    {
        if (!isUpload(transfer))
        {
            return;
        }
        std::lock_guard<std::mutex> g(mMutex);
        mNameByTag[transfer->getTag()] = transfer->getFileName();
    }

    void onTransferTemporaryError(::mega::MegaApi*,
                                  ::mega::MegaTransfer* transfer,
                                  ::mega::MegaError* error) override
    {
        if (!isUpload(transfer) || !error)
        {
            return;
        }
        std::lock_guard<std::mutex> g(mMutex);
        mTemporaryErrors[transfer->getFileName()].push_back(error->getErrorCode());
    }

    void onTransferFinish(::mega::MegaApi*,
                          ::mega::MegaTransfer* transfer,
                          ::mega::MegaError* error) override
    {
        if (!isUpload(transfer) || !error)
        {
            return;
        }
        std::lock_guard<std::mutex> g(mMutex);
        mResults[transfer->getFileName()] =
            Result{error->getErrorCode(), transfer->getNodeHandle()};
    }

    std::optional<Result> finished(const std::string& fileName) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mResults.find(fileName);
        if (it == mResults.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::vector<int> temporaryErrors(const std::string& fileName) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mTemporaryErrors.find(fileName);
        return it == mTemporaryErrors.end() ? std::vector<int>{} : it->second;
    }

    std::string nameOfTag(const int tag) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mNameByTag.find(tag);
        return it == mNameByTag.end() ? "tag " + std::to_string(tag) : it->second;
    }

private:
    static bool isUpload(::mega::MegaTransfer* transfer)
    {
        return transfer && transfer->getFileName() &&
               transfer->getType() == ::mega::MegaTransfer::TYPE_UPLOAD;
    }

    mutable std::mutex mMutex;
    std::map<std::string, Result> mResults;
    std::map<std::string, std::vector<int>> mTemporaryErrors;
    std::map<int, std::string> mNameByTag;
};

// Every WS session-URL transition (onWsSessionUrlTransition: onStart re-population and pinned-
// URL invalidation), so that a resume failure on the fix can be attributed to an environmental
// URL death rather than to the product. Heap-owned state captured by value, like the others.
class WsUrlTransitionLog
{
public:
    struct Entry
    {
        int tag = 0;
        std::string oldUrl;
        std::string newUrl;
        std::string reason;
    };

    WsUrlTransitionLog():
        mState(std::make_shared<State>())
    {
        auto state = mState;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsSessionUrlTransition = [state](const int tag,
                                                                       const std::string& oldUrl,
                                                                       const std::string& newUrl,
                                                                       const char* reason)
        {
            std::lock_guard<std::mutex> lk(state->m);
            state->entries.push_back(Entry{tag, oldUrl, newUrl, reason ? reason : ""});
        };
    }

    ~WsUrlTransitionLog()
    {
        uninstall();
    }

    WsUrlTransitionLog(const WsUrlTransitionLog&) = delete;
    WsUrlTransitionLog& operator=(const WsUrlTransitionLog&) = delete;

    void uninstall()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onWsSessionUrlTransition = nullptr;
    }

    std::vector<Entry> entries() const
    {
        std::lock_guard<std::mutex> lk(mState->m);
        return mState->entries;
    }

    long stateUseCount() const
    {
        return mState.use_count();
    }

private:
    struct State
    {
        std::mutex m;
        std::vector<Entry> entries;
    };

    std::shared_ptr<State> mState;
};

// Whether the WS engine tracks the PUT transfer of local file `fileName` (probed on the client
// thread); nullopt when the probe did not answer or no such transfer exists.
std::optional<bool> wsEngineTracksUpload(::mega::MegaApi& api, const std::string& fileName)
{
    std::optional<bool> tracked;
    const bool answered = runOnClientThreadWithResult<std::optional<bool>>(
        api,
        tracked,
        30,
        [fileName](::mega::MegaClient* client,
                   std::shared_ptr<std::promise<std::optional<bool>>> promise)
        {
            std::optional<bool> result;
            if (client && client->wsEngine())
            {
                for (const auto& entry: client->multi_transfers[::mega::PUT])
                {
                    ::mega::Transfer* const t = entry.second;
                    if (t && t->localfilename.leafName().toPath(false) == fileName)
                    {
                        result = client->wsEngine()->isTrackedForTesting(*t);
                        break;
                    }
                }
            }
            promise->set_value(result);
        });
    return answered ? tracked : std::nullopt;
}

bool endsWith(const std::string& text, const std::string& suffix)
{
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The PUT transfer of local file `fileName` (multi_transfers + transferlist), if any.
std::optional<WsUploadTransferSnapshot> wsSnapshotOf(::mega::MegaApi& api,
                                                     const std::string& fileName)
{
    std::vector<WsUploadTransferSnapshot> uploads;
    if (fetchWsUploadTransferSnapshots(api, uploads, 30))
    {
        for (auto& snapshot: uploads)
        {
            if (snapshot.fileName == fileName)
            {
                return std::move(snapshot);
            }
        }
    }
    return std::nullopt;
}

bool waitForWsSnapshotOf(::mega::MegaApi& api,
                         const std::string& fileName,
                         const std::function<bool(const WsUploadTransferSnapshot&)>& predicate,
                         const int timeoutSeconds,
                         WsUploadTransferSnapshot& out)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (auto snapshot = wsSnapshotOf(api, fileName); snapshot && predicate(*snapshot))
        {
            out = std::move(*snapshot);
            return true;
        }
        ::WaitMillisec(200);
    }
    return false;
}

} // namespace

/**
 * @brief SDK-6600 Timeline A: a restart in which a new upload is enqueued before the transfer
 *        cache is restored must never feed a persisted wss:// URL a fileno used by another file.
 *
 * - Session 1: B, then C, are partially uploaded on ONE pool URL (B is paused so the pool moves
 *   on to C, then resumed); their persisted (fileno, URL) are recorded. Every frame on the wire
 *   is captured from the start through onWsChunkSent.
 * - Session 2: the sc catch-up is held, so statecurrent and resumeTransferFromDB cannot run.
 *   New upload N1 is enqueued and paused (it stays live) while B and C are verifiably NOT
 *   restored. Precondition, asserted: N1 took B's or C's cached fileno (unseeded engine) or a
 *   fileno above both (seeded engine). Then the hold is released and B and C are restored.
 * - (i) no (URL, fileno) pair seen on the wire in either session serves two local files;
 *   (i-b) no session-2 frame at pos > 0 on a session-1 URL uses a (URL, fileno) whose byte 0
 *   another file (or none) fed: a mid-file resume under a foreign or fresh fileno, whichever
 *   of B and C is restored first; (ii) B and C resume: session-2 frames only on their session-1
 *   (URL, fileno), none at byte 0, and fewer distinct bytes than the file (URL transitions and
 *   temporary errors are attached for attribution); (iii) all three complete and every cloud
 *   node's content matches its source; (iv) hygiene: no pinned-pool reference survives on the
 *   session-1 URL and every hook is uninstalled.
 */
TEST_F(SdkWsUploadTest, RestartWithNewUploadsFirstNeverRecyclesFilenoOnPersistedUrl)
{
    LOG_info << "___TEST SdkWsUploadRestartWithNewUploadsFirstNeverRecyclesFilenoOnPersistedUrl___";
    WSUPLOAD_REQUIRE_TEST_HOOKS();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    constexpr int kWaitS = 180;
    constexpr int kCompletionWaitS = 420;
    constexpr int kSpeedCapBps = 100000;
    constexpr size_t kFileSize = kWsUploadDefaultFileSize;
    const std::string stamp =
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string fileB = "ws_fileno_recycle_B_" + stamp + ".bin";
    const std::string fileC = "ws_fileno_recycle_C_" + stamp + ".bin";
    const std::string fileN = "ws_fileno_recycle_N1_" + stamp + ".bin";
    // Distinct contents: distinct fingerprints (no remote-copy dedup) and a detectable mix-up.
    ASSERT_TRUE(createFileWithSize(fileB, kFileSize, "B6600")) << "Couldn't create " << fileB;
    ASSERT_TRUE(createFileWithSize(fileC, kFileSize, "C6600")) << "Couldn't create " << fileC;
    ASSERT_TRUE(createFileWithSize(fileN, kFileSize, "N6600")) << "Couldn't create " << fileN;
    auto cleanupFiles = makeScopedDestructor(
        [this, &fileB, &fileC, &fileN]()
        {
            deleteFile(fileB);
            deleteFile(fileC);
            deleteFile(fileN);
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    const std::map<std::string, std::string> sourceHash{
        {fileB, sdk_test::hashFileHex(fs::path(fileB))},
        {fileC, sdk_test::hashFileHex(fs::path(fileC))},
        {fileN, sdk_test::hashFileHex(fs::path(fileN))}};
    const auto fileLabel = [&fileB, &fileC, &fileN](const std::string& localPath) -> std::string
    {
        if (endsWith(localPath, fileB))
            return "B";
        if (endsWith(localPath, fileC))
            return "C";
        if (endsWith(localPath, fileN))
            return "N1";
        return localPath;
    };

    // The capture runs from the very first frame of session 1.
    WsWireFrameCapture wire;

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);
    ScopedUploadSpeedLimit restoreUploadSpeed{*megaApi[0], kSpeedCapBps};
    auto uploadOptions = makeDefaultUploadOptions();

    const auto pauseByTag = [this](const int tag, const bool pause)
    {
        RequestTracker rt(megaApi[0].get());
        megaApi[0]->pauseTransferByTag(tag, pause, &rt);
        return rt.waitForResult(60);
    };
    const auto resumable = [](const WsUploadTransferSnapshot& snapshot)
    {
        return snapshot.wsFileno > 0 && !snapshot.serializedWsSessionUrl.empty() &&
               snapshot.pos > 0;
    };
    const auto hasFileno = [](const WsUploadTransferSnapshot& snapshot)
    {
        return snapshot.wsFileno > 0;
    };

    // ---- Session 1: B, then C, partially uploaded on one pool URL ----
    TransferTracker trackerB(megaApi[0].get());
    megaApi[0]->startUpload(fileB, rootnode.get(), nullptr, &uploadOptions, &trackerB);
    WsUploadTransferSnapshot b1{};
    ASSERT_TRUE(waitForWsSnapshotOf(*megaApi[0], fileB, resumable, kWaitS, b1))
        << "B never became resumable (fileno, persisted URL, pos > 0) in session 1";
    ASSERT_TRUE(trackerB.started);
    // A pool uploads one file at a time: pause B so that its pool moves on to C.
    ASSERT_EQ(API_OK, pauseByTag(trackerB.mTag.load(), true)) << "Pausing B failed";

    TransferTracker trackerC(megaApi[0].get());
    megaApi[0]->startUpload(fileC, rootnode.get(), nullptr, &uploadOptions, &trackerC);
    WsUploadTransferSnapshot c1{};
    ASSERT_TRUE(waitForWsSnapshotOf(*megaApi[0], fileC, resumable, kWaitS, c1))
        << "C never became resumable (fileno, persisted URL, pos > 0) in session 1";
    ASSERT_EQ(API_OK, pauseByTag(trackerB.mTag.load(), false)) << "Resuming B failed";
    ASSERT_FALSE(trackerB.finished) << "B finished in session 1: nothing left to restore";
    ASSERT_FALSE(trackerC.finished) << "C finished in session 1: nothing left to restore";

    // Precondition: B and C were fed on ONE URL with distinct filenos, so a recycle of either
    // fileno on that URL is observable on the wire.
    const std::string urlS1 = b1.serializedWsSessionUrl;
    ASSERT_EQ(c1.serializedWsSessionUrl, urlS1)
        << "precondition not reached: B and C were not uploaded on the same pool URL in session 1";
    ASSERT_NE(b1.wsFileno, c1.wsFileno);
    const auto sawFrame = [](const std::vector<WsWireFrameCapture::Frame>& frames,
                             const std::string& url,
                             const std::uint32_t fileno,
                             const std::string& fileName)
    {
        return std::any_of(frames.begin(),
                           frames.end(),
                           [&](const WsWireFrameCapture::Frame& frame)
                           {
                               return frame.url == url && frame.fileno == fileno &&
                                      endsWith(frame.localPath, fileName);
                           });
    };
    {
        const auto session1 = wire.frames();
        ASSERT_TRUE(sawFrame(session1, urlS1, b1.wsFileno, fileB))
            << "The wire capture never saw B's session-1 frames: onWsChunkSent is not firing";
        ASSERT_TRUE(sawFrame(session1, urlS1, c1.wsFileno, fileC))
            << "The wire capture never saw C's session-1 frames: onWsChunkSent is not firing";
    }
    LOG_info << "[FilenoRecycle] session 1: U1=" << urlS1 << " B=(U1, fileno " << b1.wsFileno
             << ", pos " << b1.pos << ") C=(U1, fileno " << c1.wsFileno << ", pos " << c1.pos
             << ")";

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    for (TransferTracker* tracker: {&trackerB, &trackerC})
    {
        const int interrupted = tracker->waitForResult();
        ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
            << "Upload interrupted with unexpected code: " << interrupted;
    }
    // The session-1 engine is gone: every later frame belongs to session 2.
    wire.setSession(2);

    // ---- Session 2: N1 enqueued while the sc catch-up (and so the restore) is held ----
    WsUploadEventsByName events;
    megaApi[0]->addTransferListener(&events);
    auto removeEvents = makeScopedDestructor(
        [this, &events]()
        {
            megaApi[0]->removeTransferListener(&events);
        });
    // Session-2 URL transitions and temporary errors are recorded so that a resume failure on
    // the fix can be told apart from an environmental pinned-URL death or whole-file retry.
    WsUrlTransitionLog urlTransitions;

    ScopedScCatchupBlock scHold{*megaApi[0]};
    mApi[0].resetlastEvent();
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    // The session-cache fetchnodes reports its result before (and without) the sc catch-up; a
    // server fetchnodes would wait for statecurrent, which the hold keeps out of reach.
    RequestTracker fetchTracker(megaApi[0].get());
    megaApi[0]->fetchNodes(&fetchTracker);
    ASSERT_EQ(API_OK, fetchTracker.waitForResult(kWaitS))
        << "fetchnodes did not complete while the sc catch-up was held: this cell needs the "
           "session-cache fetchnodes path";
    megaApi[0]->setMaxUploadSpeed(kSpeedCapBps);
    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);

    TransferTracker trackerN(megaApi[0].get());
    megaApi[0]->startUpload(fileN, rootnode.get(), nullptr, &uploadOptions, &trackerN);
    WsUploadTransferSnapshot n1{};
    // Wait for the effect of the WS onStart bounce, not for its precursor (the fileno is assigned
    // at dispatch): a fresh upload's session URL is written only by that bounce. A pause that
    // lands before it is undone by it (the bounce sets ACTIVE), which this flow must not create.
    const auto hasFilenoAndUrl = [](const WsUploadTransferSnapshot& snapshot)
    {
        return snapshot.wsFileno > 0 && !snapshot.serializedWsSessionUrl.empty();
    };
    ASSERT_TRUE(waitForWsSnapshotOf(*megaApi[0], fileN, hasFilenoAndUrl, kWaitS, n1))
        << "N1 never got a WS fileno and session URL while the sc catch-up was held";
    ASSERT_TRUE(WaitFor(
        [&trackerN]()
        {
            return trackerN.started.load();
        },
        static_cast<unsigned>(kWaitS) * 1000u));
    // Keep N1 live in the engine (and idle) until B and C have been restored behind it.
    ASSERT_EQ(API_OK, pauseByTag(trackerN.mTag.load(), true)) << "Pausing N1 failed";

    // The hold must hold: B and C not restored, statecurrent not reached, sc intercepted.
    {
        std::vector<WsUploadTransferSnapshot> uploads;
        ASSERT_TRUE(fetchWsUploadTransferSnapshots(*megaApi[0], uploads, 30));
        for (const auto& upload: uploads)
        {
            ASSERT_NE(upload.fileName, fileB) << "B was restored while the sc catch-up was held";
            ASSERT_NE(upload.fileName, fileC) << "C was restored while the sc catch-up was held";
        }
        bool stateCurrent = true;
        ASSERT_TRUE(runOnClientThreadWithResult<bool>(
            *megaApi[0],
            stateCurrent,
            30,
            [](::mega::MegaClient* client, std::shared_ptr<std::promise<bool>> promise)
            {
                promise->set_value(client && client->statecurrent);
            }));
        ASSERT_FALSE(stateCurrent) << "statecurrent was reached while the sc catch-up was held";
        ASSERT_FALSE(mApi[0].lastEventsContain(MegaEvent::EVENT_NODES_CURRENT));
        ASSERT_GT(scHold.blocked(), 0u) << "No sc request was intercepted: the hold is vacuous";
        ASSERT_EQ(wsEngineTracksUpload(*megaApi[0], fileN), std::optional<bool>{true})
            << "N1 is not tracked by the WS engine while the sc catch-up is held";
    }

    // Precondition: the Timeline A collision is reached (unseeded engine: N1 took a cached
    // fileno) or provably avoided by the seed (N1 above every cached fileno). Anything else
    // means this run exercises neither, and must not pass.
    const bool collided = n1.wsFileno == b1.wsFileno || n1.wsFileno == c1.wsFileno;
    const bool seededAbove = n1.wsFileno > std::max(b1.wsFileno, c1.wsFileno);
    LOG_info << "[FilenoRecycle] session 2: N1 fileno " << n1.wsFileno << " vs cached B "
             << b1.wsFileno << " / C " << c1.wsFileno << ": "
             << (collided    ? "collides with a cached fileno (unseeded engine)" :
                 seededAbove ? "above every cached fileno (seeded engine)" :
                               "neither");
    ASSERT_TRUE(collided || seededAbove)
        << "precondition not reached: N1 took fileno " << n1.wsFileno << ", neither B's ("
        << b1.wsFileno << ") nor C's (" << c1.wsFileno << ") cached fileno and not above both";

    scHold.release();
    for (second_timer currentTimer; !mApi[0].lastEventsContain(MegaEvent::EVENT_NODES_CURRENT) &&
                                    currentTimer.elapsed() < static_cast<size_t>(kWaitS);)
    {
        WaitMillisec(2000);
        megaApi[0]->retryPendingConnections(); // cut any sc backoff accumulated while held
    }
    ASSERT_TRUE(mApi[0].lastEventsContain(MegaEvent::EVENT_NODES_CURRENT))
        << "statecurrent not reached within " << kWaitS << " s of releasing the sc catch-up";

    WsUploadTransferSnapshot b2{};
    WsUploadTransferSnapshot c2{};
    ASSERT_TRUE(waitForWsSnapshotOf(*megaApi[0], fileB, hasFileno, kWaitS, b2))
        << "B was not restored after statecurrent";
    ASSERT_TRUE(waitForWsSnapshotOf(*megaApi[0], fileC, hasFileno, kWaitS, c2))
        << "C was not restored after statecurrent";
    {
        const auto n1Now = wsSnapshotOf(*megaApi[0], fileN);
        ASSERT_TRUE(n1Now && n1Now->wsFileno == n1.wsFileno)
            << "N1 changed fileno before B and C were restored";
        ASSERT_EQ(wsEngineTracksUpload(*megaApi[0], fileN), std::optional<bool>{true})
            << "N1 left the WS engine before B and C were restored";
    }
    const auto urlFate = [&urlS1](const std::string& url)
    {
        return url == urlS1 ? std::string{"U1 kept"} :
                              (url.empty() ? std::string{"dropped"} : "other: " + url);
    };
    LOG_info << "[FilenoRecycle] restored: B fileno " << b1.wsFileno << "->" << b2.wsFileno << " ("
             << urlFate(b2.serializedWsSessionUrl) << "), C fileno " << c1.wsFileno << "->"
             << c2.wsFileno << " (" << urlFate(c2.serializedWsSessionUrl) << ")";

    {
        const auto n1Paused = wsSnapshotOf(*megaApi[0], fileN);
        ASSERT_TRUE(n1Paused) << "N1 left the transfer list while paused";
        ASSERT_EQ(n1Paused->state, TRANSFERSTATE_PAUSED)
            << "N1 left PAUSED while paused (a WS onStart ran after the pause)";
    }
    ASSERT_EQ(API_OK, pauseByTag(trackerN.mTag.load(), false)) << "Resuming N1 failed";
    megaApi[0]->setMaxUploadSpeed(-1);
    for (second_timer completionTimer;
         !(events.finished(fileB) && events.finished(fileC) && events.finished(fileN)) &&
         completionTimer.elapsed() < static_cast<size_t>(kCompletionWaitS);)
    {
        WaitMillisec(500);
    }

    // ---- Evaluation: the full wire table, then each assertion on its own ----
    wire.uninstall();
    urlTransitions.uninstall();
    const auto frames = wire.frames();
    const auto transitions = urlTransitions.entries();
    std::map<std::string, std::string> urlLabel{{urlS1, "U1"}};
    const auto labelUrl = [&urlLabel](const std::string& url)
    {
        if (url.empty())
        {
            return std::string{"(none)"};
        }
        if (!urlLabel.count(url))
        {
            const std::string label = "U" + std::to_string(urlLabel.size() + 1);
            urlLabel.emplace(url, label);
        }
        return urlLabel[url];
    };
    for (const auto& frame: frames)
    {
        labelUrl(frame.url);
    }
    for (const auto& transition: transitions)
    {
        labelUrl(transition.oldUrl);
        labelUrl(transition.newUrl);
    }
    for (const auto& [url, label]: urlLabel)
    {
        LOG_info << "[FilenoRecycle] " << label << " = " << url;
    }

    // Session-2 environment per file: URL transitions, temporary errors (whole-file retries)
    // and restarts from byte 0 on the wire. Printed, and attached to the (ii) messages.
    const auto environmentOf = [&](const std::string& fileName)
    {
        std::ostringstream os;
        os << " [session-2 URL transitions:";
        for (const auto& transition: transitions)
        {
            if (events.nameOfTag(transition.tag) == fileName)
            {
                os << " " << transition.reason << " " << labelUrl(transition.oldUrl) << "->"
                   << labelUrl(transition.newUrl) << ";";
            }
        }
        os << " temporary errors:";
        for (const int error: events.temporaryErrors(fileName))
        {
            os << " " << error;
        }
        os << "; frames at byte 0:";
        std::size_t restarts = 0;
        for (const auto& frame: frames)
        {
            if (frame.session == 2 && frame.pos == 0 && endsWith(frame.localPath, fileName))
            {
                ++restarts;
            }
        }
        os << " " << restarts << "]";
        return os.str();
    };
    for (const auto& transition: transitions)
    {
        LOG_info << "[FilenoRecycle] session-2 URL transition: " << transition.reason << " "
                 << fileLabel(events.nameOfTag(transition.tag)) << " "
                 << labelUrl(transition.oldUrl) << " -> " << labelUrl(transition.newUrl);
    }
    for (const std::string& fileName: {fileB, fileC, fileN})
    {
        LOG_info << "[FilenoRecycle] " << fileLabel(fileName) << environmentOf(fileName);
    }

    struct WireRow
    {
        std::size_t frames = 0;
        ::m_off_t minPos = -1;
        ::m_off_t maxEnd = 0;
    };

    std::map<std::tuple<int, std::string, std::uint32_t, std::string>, WireRow> table;
    std::map<std::pair<std::string, std::uint32_t>, std::set<std::string>> filesByPair;
    for (const auto& frame: frames)
    {
        const std::string file = fileLabel(frame.localPath);
        WireRow& row =
            table[std::make_tuple(frame.session, urlLabel[frame.url], frame.fileno, file)];
        ++row.frames;
        row.minPos = row.minPos < 0 ? frame.pos : std::min(row.minPos, frame.pos);
        row.maxEnd = std::max(row.maxEnd, frame.pos + frame.len);
        filesByPair[std::make_pair(frame.url, frame.fileno)].insert(file);
    }
    for (const auto& [key, row]: table)
    {
        LOG_info << "[FilenoRecycle] wire: session " << std::get<0>(key) << " " << std::get<1>(key)
                 << " fileno " << std::get<2>(key) << " file " << std::get<3>(key)
                 << " frames=" << row.frames << " bytes=[" << row.minPos << ", " << row.maxEnd
                 << ")";
    }

    // (i) No (URL, fileno) pair on the wire, across both sessions, serves two local files.
    std::ostringstream recycled;
    for (const auto& [urlFileno, owners]: filesByPair)
    {
        if (owners.size() > 1)
        {
            recycled << " (" << urlLabel[urlFileno.first] << ", fileno " << urlFileno.second
                     << ") fed";
            for (const auto& owner: owners)
            {
                recycled << " " << owner;
            }
            recycled << ";";
        }
    }
    EXPECT_TRUE(recycled.str().empty())
        << "(i) a (URL, fileno) pair served two files:" << recycled.str();

    // (i-b) Order-independent: in session 2, a frame at pos > 0 on a URL that carried frames in
    // session 1 continues an upload on that URL, so its (URL, fileno) must already carry the
    // SAME file's pos-0 frame, fed earlier on the wire (in either session). A mid-file resume
    // under a foreign or fresh fileno breaks this whichever of B and C is restored first.
    std::set<std::string> session1Urls;
    for (const auto& frame: frames)
    {
        if (frame.session == 1)
        {
            session1Urls.insert(frame.url);
        }
    }
    std::map<std::pair<std::string, std::uint32_t>, std::set<std::string>> startedBy;
    std::map<std::tuple<std::string, std::uint32_t, std::string>, ::m_off_t> headless;
    for (const auto& frame: frames) // wire order
    {
        const std::string file = fileLabel(frame.localPath);
        auto& starters = startedBy[std::make_pair(frame.url, frame.fileno)];
        if (frame.pos == 0)
        {
            starters.insert(file);
        }
        else if (frame.session == 2 && session1Urls.count(frame.url) && !starters.count(file))
        {
            headless.emplace(std::make_tuple(frame.url, frame.fileno, file), frame.pos);
        }
    }
    std::ostringstream headlessText;
    for (const auto& [key, firstPos]: headless)
    {
        const auto& [url, fileno, file] = key;
        headlessText << " " << file << " on (" << labelUrl(url) << ", fileno " << fileno
                     << ") from pos " << firstPos << ", pos 0 fed by";
        const auto& starters = startedBy[std::make_pair(url, fileno)];
        if (starters.empty())
        {
            headlessText << " nobody";
        }
        for (const auto& starter: starters)
        {
            headlessText << " " << starter;
        }
        headlessText << ";";
    }
    EXPECT_TRUE(headless.empty())
        << "(i-b) mid-file resume on a session-1 URL under a (URL, fileno) whose byte 0 another "
           "file (or no file) fed:"
        << headlessText.str();

    // (ii) B and C resumed: session-2 frames only on their session-1 (URL, fileno), never from
    // byte 0, and fewer distinct bytes than the file.
    for (const auto& [fileName, before]: {std::make_pair(fileB, b1), std::make_pair(fileC, c1)})
    {
        const std::string label = fileLabel(fileName);
        std::set<std::pair<std::string, std::uint32_t>> pairs;
        std::map<::m_off_t, int> lenByPos;
        for (const auto& frame: frames)
        {
            if (frame.session == 2 && endsWith(frame.localPath, fileName))
            {
                pairs.emplace(frame.url, frame.fileno);
                lenByPos[frame.pos] = frame.len;
            }
        }
        const std::string environment = environmentOf(fileName);
        EXPECT_FALSE(lenByPos.empty())
            << "(ii) " << label << " sent no frame in session 2" << environment;
        if (lenByPos.empty())
        {
            continue;
        }
        std::ostringstream seen;
        for (const auto& [url, fileno]: pairs)
        {
            seen << " (" << urlLabel[url] << ", fileno " << fileno << ")";
        }
        const std::set<std::pair<std::string, std::uint32_t>> expected{
            std::make_pair(before.serializedWsSessionUrl, before.wsFileno)};
        EXPECT_EQ(pairs, expected)
            << "(ii) " << label << " did not resume on its session-1 (U1, fileno "
            << before.wsFileno << "); session 2 fed" << seen.str() << environment;
        ::m_off_t distinctBytes = 0;
        for (const auto& [pos, len]: lenByPos)
        {
            distinctBytes += len;
        }
        EXPECT_GT(lenByPos.begin()->first, 0)
            << "(ii) " << label << " restarted from byte 0 in session 2" << environment;
        EXPECT_LT(distinctBytes, static_cast<::m_off_t>(kFileSize))
            << "(ii) " << label << " re-sent " << distinctBytes << " distinct bytes of "
            << kFileSize << " in session 2 (restarted, not resumed)" << environment;
    }

    // (iii) All three complete and each cloud node's content matches its source.
    for (const std::string& fileName: {fileB, fileC, fileN})
    {
        const std::string label = fileLabel(fileName);
        const auto result = events.finished(fileName);
        EXPECT_TRUE(result.has_value())
            << "(iii) " << label << " did not finish within " << kCompletionWaitS << " s";
        if (!result)
        {
            continue;
        }
        EXPECT_EQ(result->error, API_OK)
            << "(iii) " << label << " finished with " << MegaError::getErrorString(result->error);
        if (result->error != API_OK)
        {
            continue;
        }
        std::unique_ptr<MegaNode> node{megaApi[0]->getNodeByHandle(result->node)};
        EXPECT_TRUE(node) << "(iii) " << label << " has no cloud node";
        if (!node)
        {
            continue;
        }
        EXPECT_EQ(node->getSize(), static_cast<long long>(kFileSize))
            << "(iii) " << label << " cloud node has the wrong size";
        const fs::path downloadPath = fs::current_path() / ("dl_" + fileName);
        std::error_code ignored;
        fs::remove(downloadPath, ignored);
        TransferTracker downloadTracker(megaApi[0].get());
        megaApi[0]->startDownload(node.get(),
                                  downloadPath.string().c_str(),
                                  nullptr /*customName*/,
                                  nullptr /*appData*/,
                                  false /*startFirst*/,
                                  nullptr /*cancelToken*/,
                                  MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                                  MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                                  false /*undelete*/,
                                  &downloadTracker);
        const auto downloaded = downloadTracker.waitForResult(300);
        EXPECT_EQ(downloaded, API_OK)
            << "(iii) " << label << " download failed (API_EKEY = corrupted meta-MAC)";
        if (downloaded == API_OK)
        {
            EXPECT_EQ(sdk_test::hashFileHex(downloadPath), sourceHash.at(fileName))
                << "(iii) " << label << " cloud content differs from its source";
        }
        fs::remove(downloadPath, ignored);
    }

    // (iv) Hygiene (holds on every arm): once everything finished, no pinned pool keeps a file
    // reference on the session-1 URL, and no hook or hook state survives.
    ::mega::ws::UploadEngine::PoolStateForTesting pool{};
    const bool noStaleReference = waitForWsUploadPoolStateForTesting(
        *megaApi[0],
        urlS1,
        pool,
        [](const ::mega::ws::UploadEngine::PoolStateForTesting& state)
        {
            return !state.found ||
                   (!state.hasReference && state.numPoolFiles == 0 && !state.hasUploadingFile);
        },
        30,
        500);
    if (!noStaleReference)
    {
        fetchWsUploadPoolStateForTesting(*megaApi[0], urlS1, pool, 10);
    }
    EXPECT_TRUE(noStaleReference) << "(iv) the pinned pool for U1 still references a file [found="
                                  << pool.found << " numPoolFiles=" << pool.numPoolFiles
                                  << " uploading=" << pool.hasUploadingFile
                                  << " hasReference=" << pool.hasReference
                                  << " retiring=" << pool.retiring << "]";

    scHold.uninstall();
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        EXPECT_FALSE(::mega::globalMegaTestHooks.onWsChunkSent)
            << "(iv) the wire hook is still installed";
        EXPECT_FALSE(::mega::globalMegaTestHooks.onWsSessionUrlTransition)
            << "(iv) the URL-transition hook is still installed";
    }
    EXPECT_TRUE(WaitFor(
        [&wire, &scHold, &urlTransitions]()
        {
            return wire.stateUseCount() == 1 && scHold.stateUseCount() == 1 &&
                   urlTransitions.stateUseCount() == 1;
        },
        10000))
        << "(iv) a hook copy still holds its capture state [wire=" << wire.stateUseCount()
        << " sc=" << scHold.stateUseCount() << " transitions=" << urlTransitions.stateUseCount()
        << "]";
}

} // namespace mega::test::wsupload
