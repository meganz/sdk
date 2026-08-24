#include "integration/integration_test_utils.h"
#include "mega/gfx/isolatedprocess.h"
#include "mega/gfx/worker/client.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{

using FIBITMAPPtr = std::unique_ptr<FIBITMAP, decltype(&FreeImage_Unload)>;

FIBITMAPPtr load(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
#ifdef _WIN32
    return FIBITMAPPtr{FreeImage_LoadU(fif, image.c_str(), 0), &FreeImage_Unload};
#else
    return FIBITMAPPtr{FreeImage_Load(fif, image.c_str(), 0), &FreeImage_Unload};
#endif
}

bool isTransparency(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
    if (const auto dib = load(image, fif); dib)
    {
        return FreeImage_IsTransparent(dib.get()) == TRUE;
    }
    else
    {
        LOG_err << "Failed to load image";
        return false;
    }
}

// Get meta data tag count. -1 if there are errors
int getMetadataCount(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
    if (const auto dib = load(image, fif); dib)
    {
        return static_cast<int>(FreeImage_GetMetadataCount(FIMD_EXIF_MAIN, dib.get()));
    }
    else
    {
        LOG_err << "Failed to load image";
        return -1;
    }
};

}

class SdkTestIsolatedGfx : public SdkTest
{
protected:
    void SetUp() override;

    void TearDown() override;

    static constexpr const char* SOURCE = "test-data/gfx-processing-crash/SNC-2462__17D1439.tif";

    static constexpr const char* CRASH_IMAGE = "crash.tif";

    static constexpr const char* CRASH_THUMBNAIL = "crash_thumbnail.jpg";

    static constexpr const char* CRASH_PREVIEW = "crash_preview.jpg";

    static constexpr const char* INVALID_IMAGE = "invalid.jpg";

    static constexpr const char* INVALID_THUMBNAIL = "invalid_thumbnail.jpg";

    static constexpr const char* GOOD_IMAGE = "logo.png";

    static constexpr const char* GOOD_THUMBNAIL = "logo_thumbnail.png";

    static constexpr const char* GOOD_PREVIEW   = "logo_preview.png";

    static constexpr const char* TRANSPARENCY_IMAGE = "transparency.png";

    static constexpr const char* TRANSPARENCY_THUMBNAIL = "transparency_thumbnail.png";

    static constexpr const char* TRANSPARENCY_PREVIEW = "transparency_preview.jpg";

    static constexpr const char* ORIENTATION_IMAGE = "orientation.jpg";

    static constexpr const char* ORIENTATION_THUMBNAIL = "orientation_thumbnail.jpg";

    static constexpr const char* ORIENTATION_PREVIEW = "orientation_preview.jpg";

    // Known-good video, reused from sdk_test_sync_upload_operations_test.cpp's
    // MultimediaFileUpload so the expected properties below stay in sync with that test.
    static constexpr const char* GOOD_VIDEO = "sample_video.mp4";
    static constexpr int GOOD_VIDEO_DURATION_SECS = 5;
    static constexpr int GOOD_VIDEO_HEIGHT_PX = 360;
    static constexpr int GOOD_VIDEO_WIDTH_PX = 640;

    // TODO: no known MediaInfoLib crash reproducer is checked into artifactory yet (unlike
    // SOURCE above for FreeImage/TIFF). Source one - e.g. from whoever debugged the crashes
    // discussed for this feature - and upload it as test-data/gfx-processing-crash/<name>, then
    // point this at it. Until then MediaInfoContinueSuccessfullyAfterCrash below is written
    // and structured, but its crash step cannot actually crash the worker.
    static constexpr const char* CRASH_VIDEO = "test-data/gfx-processing-crash/CHANGEME.mp4";
};

void SdkTestIsolatedGfx::SetUp()
{
    SdkTest::SetUp();

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
}

void SdkTestIsolatedGfx::TearDown()
{
    SdkTest::TearDown();
}

/**
 * @brief GfxProcessingContinueSuccessfullyAfterCrash
 *          1. create thumbnail successfully
 *          2. create thumbnail and preview of a image which causes a gfx process crash.
 *          3. create preview still successfully after the crash
 *          4. create thumbnail of a not valid image expects false.
 *
 * @ Note:
 *          Basically a createThumbnail/createPreview might fail due to the following reason:
 *          
 *          1. The GFX process was already crashed (not running), therefore the error is 
 *             the pipe couldn't be connected
 *          2. The GFX process crashed while processing, therefore the error is others.
 *          
 *          For the 1st case, we'll retry so it is handled. For the 2nd case, we don't retry as
 *          we don't want to retry processing bad images which cause a crash. We have problems 
 *          here because gfxworker process uses multiple thread model.        
 *             When it is processing multiple GFX calls and crashes, we don't know which call is 
 *          processing bad images. So simply all calls are not retried.
 *             When the previous call results in a crash, the following immediate call may still
 *             connect to the pipe as the crash takes time to shutdown the whole process. Therefore
 *             the second call is dropped as well though it should be retried.
 *
 *          It has been discussed and we don't want to deal with these known problem at the moment
 *          as we want to start with simple. It happens rarely and the side effect is limited (thumbnail lost).
 *          We'll improve it when we find it is necessary.
 */
TEST_F(SdkTestIsolatedGfx, GfxProcessingContinueSuccessfullyAfterCrash)
{
    LOG_info << "___TEST GfxProcessingContinueSuccessfullyAfterCrash";

    MegaApi* api = megaApi[0].get();

    // 1. Create a thumbnail successfully
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + GOOD_IMAGE, GOOD_IMAGE));
    ASSERT_TRUE(api->createThumbnail(GOOD_IMAGE, GOOD_THUMBNAIL)) << "create thumbnail should succeed";

    // 2. Create thumbnail and preview of a image which result in a crash
    // the image is selected by testing, thus not guaranteed. we'd either
    // find another media file or need another alternative if it couldn't
    // consistently result in a crash

    // Get the test media file
    fs::path destination{CRASH_IMAGE};
    ASSERT_TRUE(getFileFromArtifactory(SOURCE, destination));
    ASSERT_TRUE(fs::exists(destination));

    // Gfx process would crash due to the bad media file
    ASSERT_FALSE(api->createThumbnail(CRASH_IMAGE, CRASH_THUMBNAIL));
    ASSERT_FALSE(api->createPreview(CRASH_IMAGE, CRASH_PREVIEW));

    // Don't make a call too quickly. Workaround: see note in test case desription
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    // 3. Create a preview successfully
    ASSERT_TRUE(api->createPreview(GOOD_IMAGE, GOOD_PREVIEW)) << "create preview should succeed";

    // 4. Create thumbnail of a not valid image
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + INVALID_IMAGE, INVALID_IMAGE));
    ASSERT_FALSE(api->createThumbnail(INVALID_IMAGE, INVALID_THUMBNAIL)) << "create invalid image's thumbnail should fail";

    LOG_info << "___TEST GfxProcessingContinueSuccessfullyAfterCrash end___";
}

/**
 * @brief MediaInfoUnidentifiableFileIsMarkedNotIdentified
 *          Upload a file with a media extension that mediainfo cannot identify, and check the
 *          upload completes carrying the "not identified" marker rather than no attribute.
 *
 * Extraction gives up once it has read past its byte limit without having identified both a
 * video stream and its duration (mediaInfoOpenFileWithLimits, "could not extract mediainfo data
 * within reasonable limits"), so a file of that size holding no media satisfies it without
 * needing a checked-in reproducer. The file is generated here rather than downloaded.
 *
 * The marker is the point: it records the build and library version that could not read the
 * file, so timeToRetryMediaPropertyExtraction stops every later download from extracting again.
 * A file uploaded with no fa_media at all never reaches that check.
 *
 * Unlike MediaInfoContinueSuccessfullyAfterCrash below, this covers a file the parser gives up
 * on, not the worker crashing, so it needs no crash reproducer and can run.
 */
TEST_F(SdkTestIsolatedGfx, MediaInfoUnidentifiableFileIsMarkedNotIdentified)
{
    LOG_info << "___TEST MediaInfoUnidentifiableFileIsMarkedNotIdentified";

    MegaApi* api = megaApi[0].get();

    // Must exceed the 10 MB read limit that extractMediaPropertyFileAttributes passes to
    // mediaInfoOpenFileWithLimits; the content is random so nothing is identified before then.
    static constexpr size_t SIZE_BEYOND_EXTRACTION_LIMIT = 11 * 1024 * 1024;
    const sdk_test::LocalTempFile mediaFile{fs::path{"extraction_failure.mp4"},
                                            SIZE_BEYOND_EXTRACTION_LIMIT};

    auto node = sdk_test::uploadFile(api, mediaFile.getPath());
    ASSERT_TRUE(node) << "the upload must complete even though the file could not be identified";

    // The marker cannot be seen through the media getters: MediaProperties::getMediaProperty
    // discards any shortformat >= 254, and the marker is 255, so getShortformat() and friends
    // report -1 for it exactly as they would for a file with no attribute at all. Assert on the
    // raw attribute string instead - that a type 8 attribute exists is the whole point, and
    // without it every later download of this file extracts again.
    //
    // It also arrives with the action packet that creates the node, which can still be in flight
    // when onTransferFinish releases the upload, so re-read rather than trusting the first copy.
    const MegaHandle nodeHandle = node->getHandle();
    const std::string mediaAttribute = ":" + std::to_string(::mega::fa_media) + "*";
    std::unique_ptr<char[]> attributes;
    ASSERT_TRUE(WaitFor(
        [&api, &node, &attributes, nodeHandle, &mediaAttribute]()
        {
            node.reset(api->getNodeByHandle(nodeHandle));
            if (!node)
                return false;
            attributes.reset(node->getFileAttrString());
            return attributes &&
                   std::string{attributes.get()}.find(mediaAttribute) != std::string::npos;
        },
        60000))
        << "an unidentifiable file must still carry a media attribute, but none arrived";

    // And nothing bogus must surface from it. These alone are what the test used to assert, and
    // they pass just as happily when no attribute was attached at all.
    EXPECT_EQ(node->getShortformat(), -1) << "the marker must not be reported as a real format";
    EXPECT_EQ(node->getHeight(), -1) << "no real media properties should be reported";
    EXPECT_EQ(node->getWidth(), -1) << "no real media properties should be reported";
}

/**
 * @brief MediaInfoContinueSuccessfullyAfterCrash
 *          1. upload a media file and check its media properties are correctly extracted
 *          2. upload a media file which causes a gfx process crash during extraction
 *             (the upload itself must still complete - see GfxMediaJob::complete,
 *             which drops the pending fa_media requirement rather than leaving the transfer
 *             waiting on an attribute that will never arrive)
 *          3. upload a media file and check its properties are still correctly extracted,
 *             proving the worker recovered
 *
 * @note Mirrors GfxProcessingContinueSuccessfullyAfterCrash above, which does the equivalent
 * for thumbnails. See that test's comment for why a single crash can also drop a second,
 * unrelated in-flight call.
 *
 * @note Unlike thumbnails, there is no createThumbnail-equivalent direct entry point for media
 * info - extraction is only reachable through Transfer::addAnyMissingMediaFileAttributes, so
 * this test drives it through a real upload rather than calling the gfx pipeline directly.
 *
 * @todo DISABLED because CRASH_VIDEO does not exist in artifactory yet. Unlike SOURCE above (a
 * known TIFF that crashes FreeImage), no MediaInfoLib crash reproducer is currently checked in.
 * Racing the image-crash path against a real upload was tried as a workaround and rejected: gfx
 * jobs run one at a time off a single client-side queue (GfxProc::loop), so a crash loop on
 * another thread does not keep the worker down for the media job's turn - it just adds more
 * turns to the same queue, and the media job can land in a healthy gap between them. Source a
 * real reproducer - e.g. from whoever debugged the media info crashes - and upload it to
 * test-data/gfx-processing-crash/, then point CRASH_VIDEO at it and remove DISABLED_.
 */
TEST_F(SdkTestIsolatedGfx, DISABLED_MediaInfoContinueSuccessfullyAfterCrash)
{
    LOG_info << "___TEST MediaInfoContinueSuccessfullyAfterCrash";

    MegaApi* api = megaApi[0].get();

    const auto checkVideoProperties = [](MegaNode* node)
    {
        ASSERT_TRUE(node);
        EXPECT_EQ(node->getDuration(), GOOD_VIDEO_DURATION_SECS)
            << "Duration is not correct or unavailable.";
        EXPECT_EQ(node->getHeight(), GOOD_VIDEO_HEIGHT_PX)
            << "Height is not correct or unavailable.";
        EXPECT_EQ(node->getWidth(), GOOD_VIDEO_WIDTH_PX) << "Width is not correct or unavailable.";
    };

    // 1. Upload a media file and check its properties are correctly extracted
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + GOOD_VIDEO, GOOD_VIDEO));
    auto goodNode = sdk_test::uploadFile(api, fs::path{GOOD_VIDEO});
    ASSERT_NO_FATAL_FAILURE(checkVideoProperties(goodNode.get()));

    // 2. Upload a media file which crashes the gfx process during extraction. The upload must
    // still complete - only the media properties are missing - because GfxMediaJob::complete
    // drops the pending fa_media requirement on failure instead of leaving putnodes waiting.
    fs::path crashDestination{"crash.mp4"};
    ASSERT_TRUE(getFileFromArtifactory(CRASH_VIDEO, crashDestination));
    auto crashNode = sdk_test::uploadFile(api, crashDestination);
    ASSERT_TRUE(crashNode) << "upload should still complete after a media info crash";
    EXPECT_EQ(crashNode->getDuration(), -1) << "media properties should not be set after a crash";
    EXPECT_EQ(crashNode->getWidth(), -1) << "media properties should not be set after a crash";
    EXPECT_EQ(crashNode->getHeight(), -1) << "media properties should not be set after a crash";

    // Don't make a call too quickly. Workaround: see note in
    // GfxProcessingContinueSuccessfullyAfterCrash.
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    // 3. Upload a media file and check its properties are still correctly extracted, i.e. the
    // worker recovered from the crash above.
    auto recoveredNode = sdk_test::uploadFile(api, fs::path{GOOD_VIDEO}, nullptr, "recovered.mp4");
    ASSERT_NO_FATAL_FAILURE(checkVideoProperties(recoveredNode.get()));

    LOG_info << "___TEST MediaInfoContinueSuccessfullyAfterCrash end___";
}

TEST_F(SdkTestIsolatedGfx, ThumbnailSupportTransparency)
{
    LOG_info << "___TEST ThumbnailSupportTransparency";

    // Download test data
    ASSERT_TRUE(
        getFileFromArtifactory(std::string{"test-data/"} + TRANSPARENCY_IMAGE, TRANSPARENCY_IMAGE));

    // Thumbnail and preview
    MegaApi* api = megaApi[0].get();
    ASSERT_TRUE(api->createThumbnail(TRANSPARENCY_IMAGE, TRANSPARENCY_THUMBNAIL))
        << "create thumbnail should succeed";
    ASSERT_TRUE(api->createPreview(TRANSPARENCY_IMAGE, TRANSPARENCY_PREVIEW))
        << "create preview should succeed";

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    // Check all are transparency images
    ASSERT_TRUE(isTransparency(fs::path{TRANSPARENCY_IMAGE}, FIF_PNG));
    ASSERT_EQ(FreeImage_GetFileType(TRANSPARENCY_THUMBNAIL, 0), FIF_PNG);
    ASSERT_TRUE(isTransparency(fs::path{TRANSPARENCY_THUMBNAIL}, FIF_PNG));
    ASSERT_EQ(FreeImage_GetFileType(TRANSPARENCY_PREVIEW, 0), FIF_JPEG);
    ASSERT_FALSE(isTransparency(fs::path{TRANSPARENCY_PREVIEW}, FIF_JPEG));

    LOG_info << "___TEST ThumbnailSupportTransparency end___";
}

TEST_F(SdkTestIsolatedGfx, MetaDataIsRemoved)
{
    LOG_info << "___TEST MetaDataIsRemoved";

    // Download test data
    ASSERT_TRUE(
        getFileFromArtifactory(std::string{"test-data/"} + ORIENTATION_IMAGE, ORIENTATION_IMAGE));

    // Thumbnail and preview
    MegaApi* api = megaApi[0].get();
    ASSERT_TRUE(api->createThumbnail(ORIENTATION_IMAGE, ORIENTATION_THUMBNAIL))
        << "create thumbnail should succeed";
    ASSERT_TRUE(api->createPreview(ORIENTATION_IMAGE, ORIENTATION_PREVIEW))
        << "create preview should succeed";

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    // The original image has more than one EXIF data
    ASSERT_GT(getMetadataCount(fs::path{ORIENTATION_IMAGE}, FIF_JPEG), 1);

    // The thumbnail and preview has none EXIF data
    ASSERT_EQ(getMetadataCount(fs::path{ORIENTATION_PREVIEW}, FIF_JPEG), 0);
    ASSERT_EQ(getMetadataCount(fs::path{ORIENTATION_THUMBNAIL}, FIF_JPEG), 0);

    LOG_info << "___TEST MetaDataIsRemoved end___";
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
/*
 * The worker is asked to crash on purpose with a test-only command. A crash used
 * to be produced only by feeding a malformed image that hit a bug, which is a
 * fragile approach because fixing the bug removes the crash. The explicit command
 * is deterministic and does not rely on any bug.
 *
 * Genuineness of the test relies on the automatic restart. Without it the second
 * processing never succeeds because the worker stays dead.
 */
TEST(SdkTestIsolatedGfxRestart, WorkerIsRespawnedAfterCrash)
{
    using ::mega::GfxDimension;
    using ::mega::GfxIsolatedProcess;
    using ::mega::gfx::GfxClient;

#ifdef _WIN32
    const std::string workerName{"gfxworker.exe"};
#else
    const std::string workerName{"gfxworker"};
#endif

    const std::string endpointName{"gfx_restart_test_" + std::to_string(::mega::getCurrentPid())};
    const auto executable = (sdk_test::getTestDataDir() / workerName).string();
    ASSERT_TRUE(fs::exists(executable)) << "gfxworker executable not found: " << executable;

    // A valid image whose successful processing is used as the liveness probe
    const fs::path image = fs::absolute(fs::path{"gfx_restart_logo.png"});
    ASSERT_TRUE(getFileFromArtifactory("test-data/logo.png", image));

    const std::vector<GfxDimension> dimensions{
        {200, 0}, // thumbnail
        {1000, 1000} // preview
    };

    // The worker must eventually process the image. It is retried a bounded number of
    // times to bridge the gap while the worker is starting up or restarting after a crash.
    // A healthy worker succeeds within the first attempts, a worker that is never restarted
    // exhausts the attempts and makes the caller fail
    const auto processesEventually = [&]() -> bool
    {
        for (int attempt = 0; attempt < 10; attempt++)
        {
            std::vector<std::string> images;
            if (GfxClient::create(endpointName).runGfxTask(image.string(), dimensions, images) &&
                images.size() == dimensions.size() && !images[0].empty() && !images[1].empty())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
        }
        return false;
    };

    // Starting the isolated process spawns the worker, keeps it alive and restarts it
    // automatically whenever it exits or crashes
    GfxIsolatedProcess process{
        GfxIsolatedProcess::Params{endpointName, executable, std::chrono::seconds{9}}};

    // The worker is up and serving
    ASSERT_TRUE(processesEventually()) << "worker did not come up";

    // Crash the worker on purpose. runAbort() returns only after the old worker has exited,
    // so the next probe can't be answered by it while it is still finishing.
    ASSERT_TRUE(GfxClient::create(endpointName).runAbort()) << "worker did not exit after abort";

    // It must be respawned and serve again
    ASSERT_TRUE(processesEventually()) << "worker was not respawned after the crash";
}
#endif
