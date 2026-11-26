#include "mega/testhooks.h"

#include <gmock/gmock.h>
#include <mega/auto_file_handle.h>
#include <mega/common/client_adapter.h>
#include <mega/common/database.h>
#include <mega/common/error_or.h>
#include <mega/common/node_info.h>
#include <mega/common/node_key_data.h>
#include <mega/common/query.h>
#include <mega/common/testing/cloud_path.h>
#include <mega/common/testing/file.h>
#include <mega/common/testing/path.h>
#include <mega/common/testing/single_client_test.h>
#include <mega/common/testing/utility.h>
#include <mega/common/testing/watchdog.h>
#include <mega/common/utility.h>
#include <mega/file_service/application_data.h>
#include <mega/file_service/file.h>
#include <mega/file_service/file_append_flags.h>
#include <mega/file_service/file_event.h>
#include <mega/file_service/file_event_observer_result.h>
#include <mega/file_service/file_event_vector.h>
#include <mega/file_service/file_fetch_flags.h>
#include <mega/file_service/file_flush_event.h>
#include <mega/file_service/file_id.h>
#include <mega/file_service/file_id_vector.h>
#include <mega/file_service/file_info.h>
#include <mega/file_service/file_location.h>
#include <mega/file_service/file_range.h>
#include <mega/file_service/file_range_set.h>
#include <mega/file_service/file_range_tree_utilities.h>
#include <mega/file_service/file_range_vector.h>
#include <mega/file_service/file_read_flags.h>
#include <mega/file_service/file_read_result.h>
#include <mega/file_service/file_remove_event.h>
#include <mega/file_service/file_result.h>
#include <mega/file_service/file_result_or.h>
#include <mega/file_service/file_service.h>
#include <mega/file_service/file_service_options.h>
#include <mega/file_service/file_service_result.h>
#include <mega/file_service/file_service_result_or.h>
#include <mega/file_service/file_stream_result.h>
#include <mega/file_service/file_touch_event.h>
#include <mega/file_service/file_touch_flags.h>
#include <mega/file_service/file_truncate_event.h>
#include <mega/file_service/file_truncate_flags.h>
#include <mega/file_service/file_truncate_result.h>
#include <mega/file_service/file_verification.h>
#include <mega/file_service/file_write_event.h>
#include <mega/file_service/file_write_flags.h>
#include <mega/file_service/file_write_result.h>
#include <mega/file_service/logging.h>
#include <mega/file_service/source.h>
#include <mega/file_service/testing/integration/client.h>
#include <mega/file_service/testing/integration/partial_download_recorder.h>
#include <mega/file_service/testing/integration/real_client.h>
#include <mega/file_service/testing/integration/scoped_file_event_observer.h>
#include <mega/file_service/testing/integration/scoped_file_location_provider.h>
#include <mega/file_service/utility.h>
#include <mega/http.h>
#include <mega/waiter.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sdk_test_data_provider.h>
#include <variant>
#include <vector>

namespace mega
{
namespace file_service
{

// Convenience.
std::ostream& operator<<(std::ostream& ostream, const FileLocation& location)
{
    return ostream << "{name: " << location.mName
                   << ", parent: " << toNodeHandle(location.mParentHandle) << "}";
}

// Teach gtest how to print file IDs.
void PrintTo(const FileID& id, std::ostream* ostream)
{
    *ostream << toString(id);
}

// Teach gtest how to print our file event instances.
void PrintTo(const FileFlushEvent& event, std::ostream* ostream)
{
    *ostream << "Flush {handle: " << toNodeHandle(event.mHandle) << ", id: " << toString(event.mID)
             << "}";
}

void PrintTo(const FileRemoveEvent& event, std::ostream* ostream)
{
    *ostream << "Remove {id: " << toString(event.mID) << "}";
}

void PrintTo(const FileTouchEvent& event, std::ostream* ostream)
{
    *ostream << "Touch {id: " << toString(event.mID) << ", modified: " << event.mModified << "}";
}

void PrintTo(const FileTruncateEvent& event, std::ostream* ostream)
{
    // Assume no part of the file has been "cut off."
    std::string range = "[]";

    // Actually did cut off some part of the file.
    if (event.mRange)
        range = toString(*event.mRange);

    *ostream << "Truncate {range: " << range << ", id: " << toString(event.mID)
             << ", size: " << event.mSize << "}";
}

void PrintTo(const FileWriteEvent& event, std::ostream* ostream)
{
    *ostream << "Write {range: " << event.mRange << ", id: " << toString(event.mID) << "}";
}

void PrintTo(const FileEvent& event, std::ostream* ostream)
{
    std::visit(
        [ostream](const auto& event)
        {
            PrintTo(event, ostream);
        },
        event);
}

namespace testing
{

// Convenience.
using common::ErrorOr;
using common::Expected;
using common::makeSharedPromise;
using common::NodeInfo;
using common::NodeKeyData;
using common::now;
using common::unexpected;
using common::testing::Path;
using common::testing::randomBytes;
using common::testing::randomName;
using common::testing::ScopedWatch;
using common::testing::SingleClientTest;
using common::testing::waitFor;
using common::testing::Watchdog;
using ::mega::AutoFileHandle;
using ::testing::AnyOf;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using testing::observe;
using ::testing::UnorderedElementsAre;
using ::testing::UnorderedElementsAreArray;

// Forward declaration so we can keep things ordered.
template<typename T>
struct FutureResult;

template<typename T>
using FutureResultT = typename FutureResult<T>::type;

template<typename Function, typename... Parameters>
struct IsAsynchronousFunctionCall;

template<typename Function, typename... Parameters>
constexpr auto IsAsynchronousFunctionCallV =
    IsAsynchronousFunctionCall<Function, Parameters...>::value;

template<typename T>
struct IsFuture;

template<typename T>
constexpr auto IsFutureV = IsFuture<T>::value;

// Determine the value returned by an asynchronous function call.
template<typename Function, typename... Parameters>
struct AsynchronousFunctionCallResult
{
    // Ensure that function(parameters, ...) is an asynchronous call.
    static_assert(IsAsynchronousFunctionCallV<Function, Parameters...>);

    // Convenience.
    using result = std::invoke_result_t<Function, Parameters...>;
    using type = FutureResultT<result>;
}; // AsynchronousFunctionCallResult<Function, Parameters...>

template<typename Function, typename... Parameters>
using AsynchronousFunctionCallResultT =
    typename AsynchronousFunctionCallResult<Function, Parameters...>::type;

// Determine the value returned by an std::future.
template<typename T>
struct FutureResult
{}; // FutureResult<T>

template<typename T>
struct FutureResult<std::future<T>>
{
    using type = T;
}; // FutureResult<std::future<T>>

template<typename T>
struct GenerateFailure;

template<typename E, typename T>
struct GenerateFailure<Expected<E, T>>
{
    static auto value()
    {
        return unexpected(GenerateFailure<E>::value());
    }
}; // GenerateFailure<Expected<E, T>>

template<>
struct GenerateFailure<FileResult>
{
    static auto value()
    {
        return FILE_TIMEOUT;
    }
}; // GenerateFailure<FileResult>

template<>
struct GenerateFailure<FileServiceResult>
{
    static auto value()
    {
        return FILE_SERVICE_UNEXPECTED;
    }
}; // GenerateFailure<FileServiceResult>

template<typename T>
constexpr auto GenerateFailureV = GenerateFailure<T>::value();

// Check if function(parameters, ...) is an asynchronous function call.
template<typename Function, typename... Parameters>
struct IsAsynchronousFunctionCall:
    public std::conjunction<std::is_invocable<Function, Parameters...>,
                            IsFuture<std::invoke_result_t<Function, Parameters...>>>
{}; // IsAsynchronousFunctionCall<Function, Parameters...>

// Check whether T is an std::future.
template<typename T>
struct IsFuture: public std::false_type
{}; // IsFuture<T>

template<typename T>
struct IsFuture<std::future<T>>: public std::true_type
{}; // IsFuture<std::future<T>>

// Convenience.
constexpr auto timeout = std::future_status::timeout;

struct FileServiceTestTraits
{
    using AbstractClient = Client;
    using ConcreteClient = RealClient;

    static constexpr const char* mName = "file_service";
}; // FileServiceTestTraits

class FileServiceTests: public SingleClientTest<FileServiceTestTraits>
{
    // Remove all of user's cached files and metadata.
    bool cleanup();

public:
    // Perform instance-specific setup.
    void SetUp() override;

    // Perform fixture-wide setup.
    static void SetUpTestSuite();

    // Perform instance-specific teardown.
    void TearDown() override;

    // The content of the file we want to read.
    static std::string mFileContent;

    // The handle of the file we want to read.
    static NodeHandle mFileHandle;

    // The name of the file we want to read.
    static std::string mFileName;

    // The handle of our test root directory.
    static NodeHandle mRootHandle;

    // Terminates the program if we encounter a deadlock.
    static Watchdog mWatchdog;
}; // FUSEPartialDownloadTests

// Tag type for ApplicationID.
struct TestTag
{};

// For clarity.
constexpr std::uint64_t operator""_KiB(unsigned long long value)
{
    return value * 1024;
}

constexpr std::uint64_t operator""_MiB(unsigned long long value)
{
    return value * 1024_KiB;
}

// Append content to the end of the specified file.
static auto append(const ApplicationData& applicationData,
                   const void* buffer,
                   File file,
                   std::uint64_t length) -> std::future<FileResultOr<FileWriteResult>>;

// As above but the file's content is verified before it's modified.
static auto appendVerified(const ApplicationData& applicationData,
                           const void* buffer,
                           File file,
                           std::uint64_t length) -> std::future<FileResultOr<FileWriteResult>>;

// Compare content.
static bool compare(const std::string& computed,
                    const std::string& expected,
                    std::uint64_t offset,
                    std::uint64_t length);

// Check that each range in expected is fully contained within ranges.
static bool contains(const FileRangeVector& expected, const FileRangeSet& ranges);

// Execute an asynchronous request synchronously.
template<typename Function, typename... Parameters>
auto execute(Function&& function, Parameters&&... arguments)
    -> std::enable_if_t<IsAsynchronousFunctionCallV<Function, Parameters...>,
                        AsynchronousFunctionCallResultT<Function, Parameters...>>;

// Fetch all of a file's content from the cloud.
static auto fetch(File file) -> std::future<FileResult>;

// Fetch all of a file's content from the cloud and verify its MAC.
static auto fetchVerified(File file) -> std::future<FileResult>;

// Wait until all fetches have been completed.
static auto fetchBarrier(File file) -> std::future<FileResult>;

// Flush a file's modified content to the cloud.
static auto flush(File file, bool cancelOnWrite) -> std::future<FileResult>;

// Retrieve the ID of each row in one of the service's database tables.
static FileIDVector idsInDatabase(const LocalPath& databasePath, const std::string& table);

// Mark every file in the service's database as removed.
static void markRemovedInDatabase(const LocalPath& databasePath);

// Read some content from the specified file.
static auto read(File file,
                 std::uint64_t offset,
                 std::uint64_t length,
                 ReadTag readTag) -> std::future<FileResultOr<std::string>>;

// As above but a partial read is allowed.
static auto readOnce(File file,
                     std::uint64_t offset,
                     std::uint64_t length,
                     ReadTag readTag) -> std::future<FileResultOr<std::string>>;

// As readOnce(...) but the file's content is verified before it's read.
static auto readVerified(File file,
                         std::uint64_t offset,
                         std::uint64_t length) -> std::future<FileResultOr<std::string>>;

// Reclaim a file's storage.
static auto reclaim(File file) -> std::future<FileResultOr<std::uint64_t>>;

// Reclaim zero or more files managed by client.
static auto reclaimAll(ClientPtr& client) -> std::future<FileServiceResultOr<std::uint64_t>>;

// Remove a file.
static auto remove(File file, bool serviceOnly) -> std::future<FileResult>;

// Describes a partly cached file whose cache file has been shrunk behind the
// service's back.
struct ShrunkCacheFile
{
    // The client that owns the file.
    ClientPtr mClient;

    // The file's content.
    std::string mContent;

    // The file's ID.
    FileID mID;
}; // ShrunkCacheFile

// Partly cache a 1MiB file, log out and back in so that the file must be
// reopened from the database and then shrink its cache file to 512KiB behind
// the service's back. The file is modified first if dirty is true.
static void shrinkCacheFile(bool dirty, ShrunkCacheFile& result);

// Update the specified file's modification time.
static auto touch(const ApplicationData& applicationData,
                  File file,
                  std::int64_t modified) -> std::future<FileResult>;

// As above but the file's content is verified before it's modified.
static auto touchVerified(const ApplicationData& applicationData,
                          File file,
                          std::int64_t modified) -> std::future<FileResult>;

// Convert a vector of ranges into a set of ranges.
static FileRangeSet toSet(const FileRangeVector& ranges);

// Check whether a file has been marked as verified in the service's database.
static bool verifiedInDatabase(const LocalPath& databasePath, FileID id);

// Truncate the specified file to a particular size.
static auto truncate(const ApplicationData& applicationData,
                     File file,
                     FileTruncateFlags flags,
                     std::uint64_t newSize) -> std::future<FileResultOr<FileTruncateResult>>;

// Write some content to the specified file.
static auto write(const ApplicationData& applicationData,
                  const void* buffer,
                  File file,
                  FileWriteFlags flags,
                  std::uint64_t offset,
                  std::uint64_t length) -> std::future<FileResult>;

std::string FileServiceTests::mFileContent;

NodeHandle FileServiceTests::mFileHandle;

std::string FileServiceTests::mFileName;

NodeHandle FileServiceTests::mRootHandle;

Watchdog FileServiceTests::mWatchdog(logger());

static const ApplicationID applicationID = ApplicationID::generate<TestTag>();

static const ServiceOptions DefaultOptions = []()
{
    ServiceOptions options;
    options.mFileContextReleaseDelay = std::chrono::seconds(0);
    return options;
}();

static const ReclaimOptions DefaultReclaimOptions;

static const ReclaimOptions DisableReclaim = {
    DefaultReclaimOptions.mAgeThreshold,
    DefaultReclaimOptions.mBatchSize,
    DefaultReclaimOptions.mDelay,
    DefaultReclaimOptions.mPeriod,
    std::nullopt, // mReclaimThreshold
    DefaultReclaimOptions.mReclaimTarget,
};

static constexpr auto MaxTestRunTime = std::chrono::minutes(15);
static constexpr auto MaxTestSetupTime = std::chrono::minutes(15);

TEST_F(FileServiceTests, DISABLED_measure_average_linear_read_time)
{
    // How large should the test file be?
    constexpr auto fileSize = 16_MiB;

    // How many samples should we perform?
    constexpr auto numSamples = 10ul;

    // How large should each individual read be?
    constexpr auto readSize = 8_KiB;

    // Try and create a test file for us to read from.
    auto handle = mClient->upload(randomBytes(fileSize), randomName(), mRootHandle);

    // Make sure we could create our test file.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Average read time for the entire file.
    std::uint64_t averageFileReadTime = 0ul;

    // Average read time for each range.
    std::uint64_t averageRangeReadTime = 0ul;

    // Figure out how long it takes to linearly read all our file.
    for (auto i = 0ul; i < numSamples; ++i)
    {
        // Try and open our file for reading.
        auto file = mClient->fileOpen(*handle);

        // Make sure we could open our file.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Linearly read the entire file.
        for (auto offset = 0ul; offset < fileSize; offset += readSize)
        {
            // Convenience.
            using std::chrono::duration_cast;
            using std::chrono::milliseconds;
            using std::chrono::steady_clock;

            // Track when this read began.
            auto began = steady_clock::now();

            // Try and read some data.
            auto data = execute(read, *file, offset, readSize, StreamReadTag{true});

            // Track when the read finished.
            auto elapsed = steady_clock::now() - began;

            // Make sure the read succeeded.
            ASSERT_EQ(data.errorOr(FILE_SUCCESS), FILE_SUCCESS);

            // Convenience.
            auto elapsedMs =
                static_cast<std::uint64_t>(duration_cast<milliseconds>(elapsed).count());

            // For curiosity.
            FSDebugF("Range read time: %s: %" PRIi64 " millisecond(s).",
                     toString(FileRange(offset, offset + readSize)).c_str(),
                     elapsedMs);

            // Make sure our measurements don't overflow.
            ASSERT_GE(UINT64_MAX - elapsedMs, averageFileReadTime);
            ASSERT_GE(UINT64_MAX - elapsedMs, averageRangeReadTime);

            // Update our measurements.
            averageFileReadTime += elapsedMs;
            averageRangeReadTime += elapsedMs;
        }
    }

    // Calculate the average time it took to read the entire file.
    averageFileReadTime /= numSamples;

    // Calculate the average time it took to read each range.
    averageRangeReadTime /= (fileSize / readSize) * numSamples;

    // Log our findings.
    FSDebugF("Average linear file read time: %" PRIu64 " millisecond(s)", averageFileReadTime);
    FSDebugF("Average linear range read time: %" PRIu64 " millisecond(s)", averageRangeReadTime);
}

TEST_F(FileServiceTests, add_external_succeeds)
{
    // Get a public link for our test directory.
    auto link = mClient->getPublicLink(mRootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Create a client responsible for accessing our test directory.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client into our test directory.
    ASSERT_EQ(client->login(*link), API_OK);

    // Retrieve our file's key data.
    auto keyData = client->keyData(mFileHandle, true);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Log out of the test directory.
    ASSERT_EQ(client->logout(false), API_OK);

    // Log client into a account distinct from mClient.
    ASSERT_EQ(client->login(1), API_OK);

    // Try and add the file to the client.
    auto id = client->fileService().add(mFileHandle, *keyData, mFileContent.size());
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
}

TEST_F(FileServiceTests, add_fails_with_invalid_file_key)
{
    NodeKeyData keyData;

    keyData.mIsPublicHandle = false;
    keyData.mKeyAndIV.resize(FILENODEKEYLENGTH - 1);

    auto id = mClient->fileService().add(mRootHandle, keyData, 0);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_INVALID_FILE_KEY);

    keyData.mKeyAndIV.resize(FILENODEKEYLENGTH + 1);

    id = mClient->fileService().add(mRootHandle, keyData, 0);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_INVALID_FILE_KEY);
}

TEST_F(FileServiceTests, add_public_succeeds)
{
    // Create a new client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    // Retrieve public link for our test file.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // We should be able to add mClient's test file to client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // We should get a useful error if we add the same file multiple times.
    id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_FILE_ALREADY_EXISTS);
}

TEST_F(FileServiceTests, append_succeeds)
{
    // Open file for writing.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Get our hands on the file's attributes.
    auto info = file->info();

    // Convenience.
    FileRange range(info.size() - 64_KiB, info.size() - 32_KiB);

    // Read some data just before the end of the file.
    {
        // Convenience.
        auto offset = range.mBegin;
        auto length = range.mEnd - range.mBegin;

        // Perform the read.
        auto result = execute(read, *file, offset, length, StreamReadTag{true});

        // Make sure the read completed successfully.
        ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
        ASSERT_EQ(result->size(), static_cast<std::size_t>(length));

        // Reads shouldn't dirty a file.
        ASSERT_FALSE(info.dirty());
    }

    // Convenience.
    ApplicationData appData{1, applicationID};

    // Events that we expect to receive.
    FileEventVector expected;

    // Store events emitted for our file.
    auto serviceObserver = observe(mClient->fileService());

    // Generate some data for us to append to the file.
    auto computed = randomBytes(32_KiB);

    // Latch the file's access time, modification time and size.
    auto modified = info.modified();
    auto size = info.size();

    // Try and append the data to the end of the file.
    expect(FileWriteEvent{appData, FileRange(size, size + computed.size()), info.id()},
           serviceObserver);

    auto result = execute(append, appData, computed.data(), *file, computed.size());
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result->mLength, computed.size());
    ASSERT_EQ(result->mOffset, size);

    // The file should now have two ranges.
    ASSERT_THAT(file->ranges(), ElementsAre(range, FileRange(size, size + computed.size())));

    // Make sure the file's attributes have been updated.
    ASSERT_TRUE(info.dirty());
    ASSERT_GE(info.accessed(), modified);
    ASSERT_GE(info.modified(), modified);
    ASSERT_EQ(info.size(), size + computed.size());

    // Latch current modification time and size.
    modified = info.modified();
    size = info.size();

    // Append again to make sure contigous ranges are extended.
    expect(FileWriteEvent{appData, FileRange(size, size + computed.size()), info.id()},
           serviceObserver);

    result = execute(append, appData, computed.data(), *file, computed.size());
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result->mLength, computed.size());
    ASSERT_EQ(result->mOffset, size);

    ASSERT_GE(info.modified(), modified);
    ASSERT_EQ(info.size(), size + computed.size());

    ASSERT_THAT(file->ranges(),
                ElementsAre(range, FileRange(size - computed.size(), size + computed.size())));

    // Make sure we received the events we expected.
    ASSERT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

TEST_F(FileServiceTests, attaches_media_file_attributes_on_flush_succeeds)
{
    // Generate names for our test files.
    const auto audioName = randomName() + ".mp3";
    const auto imageName = randomName() + ".png";
    const auto videoName = randomName() + ".mp4";

    // Convenience.
    using TestFile = common::testing::File;

    // Create test files on disk.
    TestFile audio(0, audioName, mScratchPath);
    TestFile image(0, imageName, mScratchPath);
    TestFile video(0, videoName, mScratchPath);

    // Populate test files from Artifactory.
    ASSERT_TRUE(getFileFromArtifactory("test-data/test_cover_png.mp3", audio.path()));
    ASSERT_TRUE(getFileFromArtifactory("test-data/logo.png", image.path()));
    ASSERT_TRUE(getFileFromArtifactory("test-data/sample_video.mp4", video.path()));

    // Create test files in the service.
    auto audioFile = mClient->fileCreate();
    auto imageFile = mClient->fileCreate();
    auto videoFile = mClient->fileCreate();

    // Make sure our test files were created successfully.
    ASSERT_EQ(audioFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(imageFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(videoFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where each file is located.
    const std::map<FileID, std::string> names = {{audioFile->info().id(), audioName},
                                                 {imageFile->info().id(), imageName},
                                                 {videoFile->info().id(), videoName}}; // names

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [names](auto id) -> std::optional<FileLocation>
        {
            // Try and locate the name for this file.
            auto iterator = names.find(id);

            // Found a name for this file.
            if (iterator != names.end())
                return FileLocation{iterator->second, mRootHandle};

            // ID doesn't denote one of our test files.
            return std::nullopt;
        },
        mClient->fileService());

    // Convenience.
    ApplicationData appData{1, applicationID};

    // Get our hands on our test data.
    const auto audioData = readFile(audio.path());
    const auto imageData = readFile(image.path());
    const auto videoData = readFile(video.path());

    // Write the data to our test files.
    ASSERT_EQ(execute(write, appData, audioData.data(), *audioFile, 0, 0, audioData.size()),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, appData, imageData.data(), *imageFile, 0, 0, imageData.size()),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, appData, videoData.data(), *videoFile, 0, 0, videoData.size()),
              FILE_SUCCESS);

    // Flush each test file's content to the cloud.
    ASSERT_EQ(execute(flush, *audioFile, false), FILE_SUCCESS);
    ASSERT_EQ(execute(flush, *imageFile, false), FILE_SUCCESS);
    ASSERT_EQ(execute(flush, *videoFile, false), FILE_SUCCESS);

    // Get our hands on each test file's node handle.
    const auto audioHandle = audioFile->info().handle();
    const auto imageHandle = imageFile->info().handle();
    const auto videoHandle = videoFile->info().handle();

    // Wait for each file to have a preview and thumbnail.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            // Clarity.
            constexpr auto PREVIEW = 1;
            constexpr auto THUMBNAIL = 0;

            // Convenience.
            const NodeHandle handles[] = {audioHandle, imageHandle, videoHandle};

            // Make sure each file has a preview and a thumbnail.
            for (auto& handle: handles)
            {
                // File doesn't have a preview.
                if (!mClient->hasFileAttribute(handle, PREVIEW))
                    return false;

                // File doesn't have a thumbnail.
                if (!mClient->hasFileAttribute(handle, THUMBNAIL))
                    return false;
            }

            // Each file has a preview and a thumbnail.
            return true;
        },
        mDefaultTimeout));

    // Make sure each media file has media attributes.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            // Clarity.
            constexpr auto MEDIA = 8;

            // Convenience.
            const NodeHandle handles[] = {audioHandle, videoHandle};

            // Make sure each file has media attributes.
            for (auto& handle: handles)
            {
                // File doesn't have a media attribute.
                if (!mClient->hasFileAttribute(handle, MEDIA))
                    return false;
            }

            // Each file has media attributes.
            return true;
        },
        mDefaultTimeout));
}

TEST_F(FileServiceTests, cancel_reads_contained_within_written_range_succeeds)
{
    // Generate some data for us to write to disk.
    auto data = randomBytes(640_KiB);

    // Open our file for writing.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we don't download all of the file's data at once.
    mClient->setDownloadSpeed(65536);

    // Begin download of three disjoint ranges.
    auto waiter0 = readOnce(*file, 0, 256_KiB, StreamReadTag{true});
    auto waiter1 = readOnce(*file, 384_KiB, 128_KiB, StreamReadTag{true});
    auto waiter2 = readOnce(*file, 768_KiB, 256_KiB, StreamReadTag{true});

    // Wait for each of our reads to provide some data.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Perform a write that touches each of our reads.
    ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 192_KiB, 640_KiB),
              FILE_SUCCESS);

    // Wait for any downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have one contiguous range.
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));

    // Computed expected content.
    auto expected = mFileContent;

    expected.replace(192_KiB, 640_KiB, data);

    // Make sure the file's content is as we expect.
    auto computed = execute(read, *file, 0, mFileContent.size(), StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(compare(*computed, expected, 0, computed->size()));
}

TEST_F(FileServiceTests, cancel_reads_that_begin_after_truncated_size)
{
    // Open our file for writing.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we don't download all of the file's data at once.
    mClient->setDownloadSpeed(65536);

    // Begin the download of three ranges.
    auto waiter0 = readOnce(*file, 0, 512_KiB, StreamReadTag{true});
    auto waiter1 = readOnce(*file, 512_KiB, 256_KiB, StreamReadTag{true});
    auto waiter2 = readOnce(*file, 768_KiB, 256_KiB, StreamReadTag{true});

    // Wait for each of our reads to provide some data.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Truncate the file down to 640KiB.
    auto result = execute(truncate, ApplicationData(), *file, 0, 640_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Wait for any downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have one 640KiB range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 640_KiB)));

    // Make sure the file's content is as we expect.
    auto computed = execute(read, *file, 0, 640_KiB, StreamReadTag{true});

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*computed, mFileContent, 0, 640_KiB));
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
// Disable the test as it is not stable on JENKINS. It is still useful to run locally sometimes
TEST_F(FileServiceTests, DISABLED_cancel_unused_downloads_succeeds)
{
    // Generate data for a test file.
    auto data = randomBytes(4_MiB);

    // Create a test file we can play with.
    auto handle = mClient->upload(data, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file for reading.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Tweak service options.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mNormalReadInactivityDelay = std::chrono::seconds(1);
            return options;
        }());

    // Make sure our downloads don't complete too quickly.
    mClient->setDownloadSpeed(16384);

    const auto scopedRecording = scopedPartialDownloadRecord();

    // Kick off four reads.
    auto result = execute(readOnce, *file, 0, 4_MiB, NormalReadTag{});

    // Make sure all of our reads succeeded.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure our reads were given valid data.
    ASSERT_TRUE(compare(*result, data, 0, result->size()));

    // There was partial downloads
    ASSERT_GT(PartialDownloadRecorder::instance().snapshot().size(), 0);

    // Wait until all but one download has been cancelled.
    FileRangeVector downloading;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return (downloading = file->downloading()).empty();
        },
        mDefaultTimeout));

    ASSERT_EQ(downloading, FileRangeVector());

    // Make sure the entire file hasn't been downloaded.
    auto downloaded = file->ranges();

    ASSERT_EQ(downloaded.size(), 1u);
    EXPECT_EQ(downloaded.front().mBegin, 0u);
    EXPECT_LT(downloaded.front().mEnd, 4_MiB);
}
#endif

TEST_F(FileServiceTests, cleans_cache_on_logout_succeeds)
{
    // Create a client we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Create two test files in the cloud.
    const auto handle0 = client->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle0.errorOr(API_OK), API_OK);

    const auto handle1 = client->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle1.errorOr(API_OK), API_OK);

    // Convenience.
    const auto id0 = FileID::from(*handle0);
    const auto id1 = FileID::from(*handle1);

    // Open the first file.
    auto file = client->fileOpen(id0);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Read all of the file's content.
    ASSERT_EQ(execute(fetch, std::move(*file)), FILE_SUCCESS);

    // Open the second file.
    file = client->fileOpen(id1);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Change the file's modification time.
    ASSERT_EQ(execute(touch, ApplicationData(), std::move(*file), now() + 5), FILE_SUCCESS);

    // Where is the service storing its database?
    const auto databasePath = client->fileService().databasePath();
    ASSERT_EQ(databasePath.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Where is the service storing our two files?
    const auto path0 = client->fileService().userFilePath(id0);
    ASSERT_EQ(path0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    const auto path1 = client->fileService().userFilePath(id1);
    ASSERT_EQ(path1.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Save the client's session.
    auto sessionToken = client->sessionToken();
    ASSERT_EQ(sessionToken.errorOr(API_OK), API_OK);

    // Log out the client.
    client->logout(true);

    // Returns the IDs of each file in the database.
    auto cachedFileIDs = [](const auto& databasePath)
    {
        // Convenience.
        using common::Database;
        using common::Query;

        // Try and open the database.
        Database database(logger(), databasePath);

        // Record the ID of each file in the database.
        FileIDVector ids;
        auto query = database.query();

        query = "select id from files";

        for (query.execute(); query; ++query)
            ids.emplace_back(query.field("id").get<FileID>());

        // Return the IDs of each file in the database.
        return ids;
    }; // cachedFileIDs

    // Convenience.
    using std::filesystem::exists;

    // The database should still be present on disk.
    ASSERT_TRUE(exists(Path(*databasePath)));

    // Both files should still be present on disk.
    ASSERT_TRUE(exists(Path(*path0)));
    ASSERT_TRUE(exists(Path(*path1)));

    // Both files should still be present in the database.
    ASSERT_THAT(cachedFileIDs(*databasePath), UnorderedElementsAre(id0, id1));

    // Log the client back in, resuming the prior session.
    ASSERT_EQ(client->login(*sessionToken), API_OK);

    // Log the client out for real this time.
    ASSERT_EQ(client->logout(false), API_OK);

    // The database should still be present on disk.
    ASSERT_TRUE(exists(Path(*databasePath)));

    // Only the file we modified should remain on disk.
    ASSERT_FALSE(exists(Path(*path0)));
    ASSERT_TRUE(exists(Path(*path1)));

    // Only the file we modified should remain in the database.
    ASSERT_THAT(cachedFileIDs(*databasePath), ElementsAre(id1));
}

TEST_F(FileServiceTests, cloud_file_removed_when_parent_removed)
{
    // Create a tree we can mess with.
    auto d0 = mClient->makeDirectory(randomName(), mRootHandle);
    ASSERT_EQ(d0.errorOr(API_OK), API_OK);

    auto d1 = mClient->makeDirectory(randomName(), *d0);
    ASSERT_EQ(d1.errorOr(API_OK), API_OK);

    auto d0f = mClient->upload(randomBytes(512), randomName(), *d0);
    ASSERT_EQ(d0f.errorOr(API_OK), API_OK);

    auto d1f = mClient->upload(randomBytes(512), randomName(), *d1);
    ASSERT_EQ(d1f.errorOr(API_OK), API_OK);

    // Open d0f and d1f.
    auto file0 = mClient->fileOpen(*d0f);
    ASSERT_EQ(file0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    auto file1 = mClient->fileOpen(*d1f);
    ASSERT_EQ(file1.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can receive file events.
    auto serviceObserver = observe(mClient->fileService());

    // Remove d0 and by proxy, d0f, d1 and d1f.
    expect(FileRemoveEvent{*d0f, file0->info().id()}, serviceObserver);
    expect(FileRemoveEvent{*d1f, file1->info().id()}, serviceObserver);

    ASSERT_EQ(mClient->remove(*d0), API_OK);

    // Make sure our files are marked as removed.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return file0->info().removed() && file1->info().removed();
        },
        mDefaultTimeout));

    EXPECT_TRUE(file0->info().removed());
    EXPECT_TRUE(file1->info().removed());

    // Make sure we received remove events.
    EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

TEST_F(FileServiceTests, cloud_file_removed_when_removed_in_cloud)
{
    // Create a test file in the cloud.
    auto handle = mClient->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our test file.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can receive file events.
    auto serviceObserver = observe(mClient->fileService());

    // Remove the file from the cloud.
    expect(FileRemoveEvent{*handle, file->info().id()}, serviceObserver);

    ASSERT_EQ(mClient->remove(*handle), API_OK);

    // Make sure our file's been marked as removed.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return file->info().removed();
        },
        mDefaultTimeout));

    EXPECT_TRUE(file->info().removed());

    // And that we received a remove event.
    EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

TEST_F(FileServiceTests, create_flush_succeeds)
{
    // Generate a name for our file.
    auto name = randomName();

    // Create a new file.
    auto file = mClient->fileCreate();

    // Make sure the file was created.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id(), &name](auto id) -> std::optional<FileLocation>
        {
            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Generate some data for us to write to the file.
    auto expected = randomBytes(128_KiB);

    // Write data to the file.
    ASSERT_EQ(execute(write, ApplicationData(), expected.data(), *file, 0, 0, 128_KiB),
              FILE_SUCCESS);

    // Try and flush the file to the cloud.
    auto handle = [file = std::move(file)]() mutable -> FileResultOr<NodeHandle>
    {
        // So we can receive file events.
        auto serviceObserver = observe(mClient->fileService());

        // Convenience.
        auto info = file->info();

        // Latch the file's access and modification time.
        auto accessed = info.accessed();
        auto modified = info.modified();

        // Try and flush the file to the cloud.
        auto result = execute(flush, *file, false);

        // Couldn't flush the file to the cloud.
        if (result != FILE_SUCCESS)
            return unexpected(result);

        // Make sure the file's access time has been bumped.
        EXPECT_GE(info.accessed(), accessed);

        // And that the file's modification time is unchanged.
        EXPECT_EQ(info.modified(), modified);

        // Make sure we received the events we expected.
        expect(FileFlushEvent{info.handle(), info.id()}, serviceObserver);

        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

        // One or more of our expectations failed.
        if (HasFailure())
            return unexpected(FILE_FAILED);

        // Return the file's handle.
        return file->info().handle();
    }();

    // Make sure we were able to flush the file to the cloud.
    ASSERT_EQ(handle.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Check that the file exists in the cloud.
    auto node = mClient->get(mRootHandle, name);
    ASSERT_EQ(node.errorOr(API_OK), API_OK);
    ASSERT_EQ(node->mHandle, *handle);

    // Reopen the file.
    file = mClient->fileOpen(*handle);

    // Make sure the file was opened successfully.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the data we uploaded was the data we wrote.
    auto computed = execute(read, *file, 0, 128_KiB, StreamReadTag{true});

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(computed->compare(expected), 0);
}

TEST_F(FileServiceTests, create_succeeds)
{
    FileID id0;

    // Create a file and latch its ID.
    {
        // Try and create a file.
        auto file = mClient->fileCreate();

        // Make sure the file was created.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Make sure we can get information about the file.
        auto info0 = file->info();
        auto info1 = mClient->fileInfo(info0.id());

        ASSERT_EQ(info1.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
        ASSERT_EQ(info0, *info1);

        // Make sure the file isn't associated with any node.
        EXPECT_TRUE(info0.handle().isUndef());

        // And that the file's empty.
        EXPECT_EQ(info0.size(), 0u);

        // And that its access and modification time have been set.
        EXPECT_EQ(info0.accessed(), info0.modified());

        // Latch the file's ID.
        id0 = info0.id();

        // Remove the file from storage.
        ASSERT_EQ(execute(remove, *file, false), FILE_SUCCESS);
    }

    // Make sure the file's been purged from storage.
    auto info = mClient->fileInfo(id0);
    ASSERT_EQ(info.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_UNKNOWN_FILE);

    // Try and create a new file.
    auto file1 = mClient->fileCreate();
    ASSERT_EQ(file1.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure our original file's ID was recycled.
    EXPECT_EQ(file1->info().id(), id0);

    // Create a new file.
    auto file2 = mClient->fileCreate();
    ASSERT_EQ(file2.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure it has a newly generated ID.
    EXPECT_NE(file2->info().id(), id0);
}

TEST_F(FileServiceTests, create_write_succeeds)
{
    // Create a new file.
    auto file = mClient->fileCreate();

    // Make sure the file was created.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can track what events were emitted for our file.
    auto serviceObserver = observe(mClient->fileService());

    // Generate some data for us to write to the file.
    auto data = randomBytes(64_KiB);

    // Convenience.
    ApplicationData appData{1, applicationID};

    // Try and write data to the file.
    expect(FileWriteEvent{appData, FileRange(128_KiB, 192_KiB), file->info().id()},
           serviceObserver);

    ASSERT_EQ(execute(write, appData, data.data(), *file, 0, 128_KiB, 64_KiB), FILE_SUCCESS);

    // Make sure the file's size is correct.
    ASSERT_EQ(file->info().size(), 192_KiB);

    // The file should have one range starting from the beginning of the file.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 192_KiB)));

    // All data before what we wrote should be zeroed.
    auto computed = execute(read, *file, 0, 128_KiB, StreamReadTag{true});

    // Make sure the read succeeded.
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure the data we read is nothing but zeroes.
    ASSERT_EQ(computed->find_first_not_of('\0'), std::string::npos);

    // We should be able to read back what we wrote.
    computed = execute(read, *file, 128_KiB, 64_KiB, StreamReadTag{true});

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(data, *computed);

    // Write more data to the file.
    expect(FileWriteEvent{appData, FileRange(320_KiB, 384_KiB), file->info().id()},
           serviceObserver);

    ASSERT_EQ(execute(write, appData, data.data(), *file, 0, 320_KiB, 64_KiB), FILE_SUCCESS);

    // Make sure the file's size is correct.
    ASSERT_EQ(file->info().size(), 384_KiB);

    // We should still have a single range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 384_KiB)));

    // We should be able to read back what we wrote.
    computed = execute(read, *file, 320_KiB, 64_KiB, StreamReadTag{true});

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(data, *computed);

    // Make sure we received the events we were expecting.
    ASSERT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

TEST_F(FileServiceTests, fetch_succeeds)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Read some ranges from the file.
    auto result0 = execute(read, *file, 256_KiB, 256_KiB, StreamReadTag{true});
    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    auto result1 = execute(read, *file, 768_KiB, 128_KiB, StreamReadTag{true});
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Reads shouldn't dirty a file.
    ASSERT_FALSE(file->info().dirty());

    // Make sure two ranges are active.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(256_KiB, 512_KiB), FileRange(768_KiB, 896_KiB)));

    // Try and fetch the rest of the file's content.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Fetching shouldn't dirty a file.
    ASSERT_FALSE(file->info().dirty());

    // We should now have a single range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));
}

TEST_F(FileServiceTests, file_destroyed_on_client_thread_during_read_callback_succeeds)
{
    // Open our test file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the client doesn't complete the download in one hit.
    mClient->setDownloadSpeed(8192);

    // Try and read all of the file's data.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // Transmits read result to our waiter.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and read all of the file's data.
        //
        // Note that our callback will only be executed once.
        file.read(
            [file, notifier](auto&& result) mutable
            {
                // Called to notify our waiter on the client's thread.
                auto notify = [](auto&, auto& notifier, auto result, auto&)
                {
                    notifier->set_value(result);
                }; // notify

                // Notify our waiter from the client's thread.
                mClient->execute(std::bind(std::move(notify),
                                           std::move(file),
                                           std::move(notifier),
                                           result.errorOr(FILE_SUCCESS),
                                           std::placeholders::_1));
            },
            0,
            0,
            mFileContent.size(),
            StreamReadTag{true});

        // Return a waiter to our caller.
        return notifier->get_future();
    }();

    // Wait for the read (and destruction of file) to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
}

// A file that's been modified locally can't be repaired from the cloud: when
// its cache file turns out to be smaller than expected, the file is shrunk so
// that what remains of it is consistent.
TEST_F(FileServiceTests, dirty_file_truncated_on_open_when_unexpectedly_smaller_on_disk)
{
    // Shrink the cache file of a modified file.
    ShrunkCacheFile shrunk;

    ASSERT_NO_FATAL_FAILURE(shrinkCacheFile(true, shrunk));

    // Convenience.
    auto& client = shrunk.mClient;
    const auto id = shrunk.mID;

    // So we can test whether we receive a file truncation event.
    auto observer = observe(client->fileService());

    // Reopen the test file.
    auto file = client->fileOpen(id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // The file must still be dirty.
    ASSERT_TRUE(file->info().dirty());

    // Make sure the file's been truncated.
    ASSERT_EQ(file->info().size(), 512_KiB);

    // And its ranges updated or removed as necessary.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(0, 256_KiB),
                            FileRange(320_KiB, 448_KiB),
                            FileRange(480_KiB, 512_KiB)));

    // Make sure we receive a file truncation event.
    observer.expect(FileTruncateEvent{ApplicationData(), FileRange(512_KiB, 1_MiB), id, 512_KiB});

    ASSERT_TRUE(observer.satisfied(mDefaultTimeout));
}

// A file that hasn't been modified locally can always be repaired from the
// cloud: when its cache file turns out to be smaller than expected, only the
// cached data beyond the cache file's end is forgotten. The file's size must
// not change, otherwise a reader would be told the file ends early.
TEST_F(FileServiceTests, clean_file_keeps_size_on_open_when_unexpectedly_smaller_on_disk)
{
    // Shrink the cache file of an unmodified file.
    ShrunkCacheFile shrunk;

    ASSERT_NO_FATAL_FAILURE(shrinkCacheFile(false, shrunk));

    // Convenience.
    auto& client = shrunk.mClient;
    const auto& content = shrunk.mContent;

    // So we can test whether we receive a file truncation event.
    auto observer = observe(client->fileService());

    // Reopen the test file.
    auto file = client->fileOpen(shrunk.mID);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // The file hasn't been modified so its size must be unchanged.
    ASSERT_EQ(file->info().size(), 1_MiB);
    ASSERT_FALSE(file->info().dirty());

    // Only the ranges beyond the cache file's end should've been forgotten.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(0, 256_KiB),
                            FileRange(320_KiB, 448_KiB),
                            FileRange(480_KiB, 512_KiB)));

    // Nothing about the file itself has changed so it mustn't have been
    // reported as truncated.
    for (const auto& event: observer.events())
        ASSERT_FALSE(std::holds_alternative<FileTruncateEvent>(event));

    // The forgotten data must be downloaded again when it's next read.
    auto computed = execute(read, *file, 480_KiB, 320_KiB, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*computed, content, 480_KiB, 320_KiB));

    // And be back on disk.
    ASSERT_TRUE(contains({FileRange(480_KiB, 800_KiB)}, toSet(file->ranges())));
}

TEST_F(FileServiceTests, flush_after_modification_succeeds)
{
    // Flush modifications after one second.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumFileFlushDelay = std::chrono::seconds(2);
            options.mMinimumFileFlushDelay = std::chrono::seconds(2);
            return options;
        }());

    // Create a file we can safely modify.
    auto file = mClient->fileCreate();

    // Make sure we could open our file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where our file should be uploaded.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id()](auto id) -> std::optional<FileLocation>
        {
            static const auto name = randomName();

            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Convenience.
    auto info = file->info();

    // True if the file's remote node is up to date.
    auto flushed = [&, handle = NodeHandle()]() mutable
    {
        // Our file's modifications haven't been flushed.
        if (info.dirty())
            return false;

        // File's node handle hasn't changed.
        if (handle == info.handle())
            return false;

        // Get our hands on the file's remote node.
        auto node = mClient->get(info.handle());

        // File has no remote node.
        if (!node)
            return false;

        // Node's attributes aren't up to date.
        if (info.modified() != node->mModified ||
            info.size() != static_cast<std::uint64_t>(node->mSize))
            return false;

        // Keep track of the file's updated node handle.
        handle = info.handle();

        // File's been flushed to the cloud.
        return true;
    }; // match

    // Wait for our new file to be flushed to the cloud.
    EXPECT_TRUE(waitFor(flushed, mDefaultTimeout));

    // Make sure modification time changes.
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Write some data to our file.
    ASSERT_EQ(execute(write, ApplicationData(), "foo", *file, 0, 0, 3), FILE_SUCCESS);
    EXPECT_TRUE(waitFor(flushed, mDefaultTimeout));

    // Make sure modification time changes.
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Append some data to our file.
    auto result = execute(append, ApplicationData(), "bar", *file, 3);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(waitFor(flushed, mDefaultTimeout));

    // Make sure modification time changes.
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Change our file's modification time.
    ASSERT_EQ(execute(touch, ApplicationData(), *file, 0), FILE_SUCCESS);
    EXPECT_TRUE(waitFor(flushed, mDefaultTimeout));
}

TEST_F(FileServiceTests, flush_blocks_write_succeeds)
{
    // Create a file that we can flush.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id()](auto id) -> std::optional<FileLocation>
        {
            static const auto name = randomName();

            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Flush our file to the cloud.
    auto waiter = flush(*file, false);

    // Modifications should block until the flush has completed.
    auto result = execute(truncate, ApplicationData(), *file, 0, 256_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Wait for the flush to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the flush was successful.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, flush_cancel_on_client_logout_succeeds)
{
    // Create a client that we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Upload content so we have a file we can safely mess with.
    auto handle = client->upload(randomBytes(512_KiB), randomName(), "/z");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file so we can modify it.
    auto file = client->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Truncate the file so it's considered modified.
    auto result = execute(truncate, ApplicationData(), *file, 0, 256_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Retrieve the file's remaining content.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Make sure the upload doesn't complete before we logout the client.
    client->setUploadSpeed(4096);

    // Try and flush our local changes.
    auto waiter = flush(std::move(*file), false);

    // Give the File Service a little time to begin the flush.
    std::this_thread::sleep_for(std::chrono::milliseconds(256));

    // Log out the client.
    EXPECT_EQ(client->logout(true), API_OK);

    // Wait for the flush to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the flush was cancelled.
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);
}

TEST_F(FileServiceTests, flush_cancel_on_file_destruction_succeeds)
{
    // Upload content so we have a file we can safely mess with.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), "/z");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file so we can modify it.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Initiate truncate and fetch requests.
    auto truncated = truncate(ApplicationData(), *file, 0, 256_KiB);
    auto fetched = fetch(*file);

    // Make sure our truncate request completed succesfully.
    ASSERT_NE(truncated.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(truncated.get().errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure our fetch request completed successfully.
    ASSERT_NE(fetched.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(fetched.get(), FILE_SUCCESS);

    // Make sure the upload doesn't complete before we can the file.
    mClient->setUploadSpeed(4096);

    // Flush the file.
    auto waiter = [](File file)
    {
        // So we can wait for the request to complete.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and flush our changes to the cloud.
        file.flush(
            [notifier](FileResult result)
            {
                return notifier->set_value(result);
            },
            true);

        // Return waiter to our caller.
        return notifier->get_future();
    }(std::move(*file));

    // Wait for the flush to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the flush was cancelled.
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);
}

TEST_F(FileServiceTests, flush_cancel_on_write_succeeds)
{
    // Create a file that we can flush.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Flush modified files after fifteen seconds.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumFileFlushDelay = std::chrono::seconds(15);
            options.mMinimumFileFlushDelay = std::chrono::seconds(15);
            return options;
        }());

    // So we can detect when the file's been flushed.
    auto observer = observe(mClient->fileService());

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id()](auto id) -> std::optional<FileLocation>
        {
            static const auto name = randomName();

            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Flush the file to the cloud but allow the flush to be cancelled by a write.
    auto waiter = flush(*file, true);

    // Modifying the file should cancel the flush.
    auto result = execute(truncate, ApplicationData(), *file, 0, 256_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Wait for the flush to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the flush was cancelled.
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);

    // Make sure our modifications are eventually flushed.
    auto handle = file->info().handle();

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !(handle = file->info().handle()).isUndef();
        },
        mDefaultTimeout));

    ASSERT_FALSE(handle.isUndef());
}

TEST_F(FileServiceTests, flush_clears_dirty_status_succeeds)
{
    // Create a client we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Create a file we can safely modify.
    auto handle = client->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Modify the file so it becomes dirty.
    {
        // Open the file for IO.
        auto file = client->fileOpen(*handle);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Truncate the file so it becomes dirty.
        auto truncated = execute(truncate, ApplicationData{}, *file, 0, 256u);
        ASSERT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Eagerly flush our modifications to the cloud.
        ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

        // Make sure the file isn't dirty.
        ASSERT_FALSE(file->info().dirty());
    }

    // Save this client's session.
    auto session = client->sessionToken();
    ASSERT_EQ(session.errorOr(API_OK), API_OK);

    // Log the client out, taking care to keep our session alive.
    ASSERT_EQ(client->logout(true), API_OK);

    // Log the client back in.
    ASSERT_EQ(client->login(*session), API_OK);

    // Get information about our file.
    auto info = client->fileInfo(*handle);
    ASSERT_EQ(info.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the file isn't dirty.
    ASSERT_FALSE(info->dirty());
}

TEST_F(FileServiceTests, flush_modified_files_on_startup_succeeds)
{
    // Create a client we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Create a file we can safely modify.
    auto handle = client->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our file for IO.
    auto file = client->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the file's modification time changes.
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Generate some data for us to write to the file.
    auto data = randomBytes(128);

    // Append some data to the file so the file's size changes.
    auto result = execute(append, ApplicationData(), data.data(), std::move(*file), data.size());
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Dump the client's session.
    auto session = client->sessionToken();
    ASSERT_EQ(session.errorOr(API_OK), API_OK);

    // Log out the client.
    ASSERT_EQ(client->logout(true), API_OK);

    // Flush modified files immediately after login.
    client->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumFileFlushDelay = std::chrono::seconds(1);
            options.mMinimumFileFlushDelay = std::chrono::seconds(1);
            return options;
        }());

    // Log the client back in.
    ASSERT_EQ(client->login(*session), API_OK);

    // Get our hands on our file's information.
    auto info = client->fileInfo(*handle);
    ASSERT_EQ(info.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Wait for our file's modifications to be flushed to the cloud.
    //
    // NOTE: This correctly checks that our file's modifications have been
    // flushed to the cloud because the existing (old node) won't match the
    // file's updated modification time and size.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            // Get our hands on the file's cloud node.
            auto node = client->get(info->handle());

            // Node isn't in the cloud.
            if (!node)
                return false;

            // Make sure the node's attributes are up to date.
            return info->modified() == node->mModified &&
                   info->size() == static_cast<std::uint64_t>(node->mSize);
        },
        mDefaultTimeout));
}

TEST_F(FileServiceTests, flush_removed_file_fails)
{
    // Create a file we can safely remove.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);

    // Make sure we could create our file.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file.
    auto file = mClient->fileOpen(*handle);

    // Make sure we could open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Retrieve the file's data.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Remove the file from the cloud.
    ASSERT_EQ(mClient->remove(*handle), API_OK);

    // Touch the file so that it has been modified.
    ASSERT_EQ(execute(touch, ApplicationData(), *file, now() + 1), FILE_SUCCESS);

    // You shouldn't be able to flush a file that has been removed.
    ASSERT_EQ(execute(flush, *file, false), FILE_REMOVED);
}

TEST_F(FileServiceTests, reopen_by_handle_after_purge_succeeds)
{
    auto initial = randomBytes(512_KiB);

    auto oldHandle = mClient->upload(initial, randomName(), "/z");
    ASSERT_EQ(oldHandle.errorOr(API_OK), API_OK);

    auto oldFile = mClient->fileOpen(*oldHandle);
    ASSERT_EQ(oldFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    auto content = randomBytes(128_KiB);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *oldFile, 0, 128_KiB, 128_KiB),
              FILE_SUCCESS);

    ASSERT_EQ(execute(flush, *oldFile, false), FILE_SUCCESS);

    auto newHandle = oldFile->info().handle();
    ASSERT_NE(newHandle, *oldHandle);

    // Keep the purged file context alive so its tombstone remains in the database.
    auto pinnedFile = *oldFile;

    ASSERT_EQ(execute(remove, std::move(*oldFile), true), FILE_SUCCESS);

    auto newFile = mClient->fileOpen(newHandle);
    ASSERT_EQ(newFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
}

TEST_F(FileServiceTests, flush_succeeds)
{
    // Generate content for us to mutate.
    auto initial = randomBytes(512_KiB);

    // Upload content so we have a file we can safely mess with.
    auto oldHandle = mClient->upload(initial, randomName(), "/z");
    ASSERT_EQ(oldHandle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto oldFile = mClient->fileOpen(*oldHandle);
    ASSERT_EQ(oldFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some content for us to write to the file.
    auto content = randomBytes(128_KiB);

    // Write content to our file.
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *oldFile, 0, 128_KiB, 128_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *oldFile, 0, 384_KiB, 128_KiB),
              FILE_SUCCESS);

    // Make sure the file's been marked as dirty.
    ASSERT_TRUE(oldFile->info().dirty());

    // Keep track of the file's expected content.
    auto expected = initial;

    expected.replace(128_KiB, 128_KiB, content);
    expected.replace(384_KiB, 128_KiB, content);

    // Flush our modifications to the cloud.
    {
        // So we can receive file events.
        auto serviceObserver = observe(mClient->fileService());

        // Latch the file's ID.
        auto id = oldFile->info().id();

        // Flush our modifications to the cloud.
        ASSERT_EQ(execute(flush, *oldFile, false), FILE_SUCCESS);

        // Make sure the file's ID hasn't changed.
        ASSERT_EQ(oldFile->info().id(), id);

        // Make sure the file's no longer marked as dirty.
        ASSERT_FALSE(oldFile->info().dirty());

        // Make sure we received a flush event.
        expect(FileFlushEvent{oldFile->info().handle(), id}, serviceObserver);

        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
    }

    // Latch the file's new handle.
    auto newHandle = oldFile->info().handle();

    // Make sure the file's handle has changed.
    ASSERT_NE(newHandle, *oldHandle);

    // Make sure our updated file's in the cloud.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(newHandle);
        },
        mDefaultTimeout));

    // Better log message in Jenkins.
    EXPECT_EQ(mClient->get(newHandle).errorOr(API_OK), API_OK);

    if (HasFailure())
        return;

    // Make sure the file hasn't been marked as removed.
    ASSERT_FALSE(oldFile->info().removed());

    // Make sure we can get information about the file using its new handle.
    {
        auto info = mClient->fileInfo(newHandle);
        ASSERT_EQ(info.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
        ASSERT_EQ(info->id(), oldFile->info().id());
    }

    // Remove the file from storage.
    ASSERT_EQ(execute(remove, std::move(*oldFile), true), FILE_SUCCESS);

    // newHandle and oldHandle now represent distinct files.
    auto newFile = mClient->fileOpen(newHandle);
    ASSERT_EQ(newFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    oldFile = mClient->fileOpen(*oldHandle);
    ASSERT_EQ(oldFile.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure newFile and oldFile are distinct.
    ASSERT_NE(newFile->info().id(), oldFile->info().id());

    // Make sure oldFile's content is unchanged.
    auto computed = execute(read, *oldFile, 0, 512_KiB, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(computed, initial);

    // Make sure newFile's content includes our changes.
    computed = execute(read, *newFile, 0, 512_KiB, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(computed, expected);

    // Touch the file so that it's considered modified.
    ASSERT_EQ(execute(touch, ApplicationData(), *newFile, newFile->info().modified() - 1),
              FILE_SUCCESS);

    // Disable versioning.
    //
    // The reason for this is that when we upload a new version of our file,
    // the original version will first be removed and we want to make sure
    // the node event logic properly handles this situation.
    mClient->useVersioning(false);

    // So we can receive file events.
    auto serviceObserver = observe(mClient->fileService());

    // Flush our file to the cloud.
    ASSERT_EQ(execute(flush, *newFile, false), FILE_SUCCESS);

    // Make sure our file's handle has changed.
    oldHandle = newHandle;
    newHandle = newFile->info().handle();

    ASSERT_NE(oldHandle, newHandle);

    // Make sure we received a flush event.
    expect(FileFlushEvent{newHandle, newFile->info().id()}, serviceObserver);

    EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

    // Make sure our updated file is in the cloud.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(newHandle);
        },
        mDefaultTimeout));

    EXPECT_EQ(mClient->get(newHandle).errorOr(API_OK), API_OK);

    if (HasFailure())
        return;

    // Make sure our file hasn't been marked as removed.
    ASSERT_FALSE(newFile->info().removed());
}

TEST_F(FileServiceTests, foreign_files_are_read_only)
{
    // Create a foreign client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    // Get the public link for mClient's test file.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Add mClient's test file to client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Open the added file.
    auto file = client->fileOpen(*id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some data for us to write to the file.
    auto data = randomBytes(512);

    // Convenience.
    auto info = [info = file->info()]()
    {
        return std::make_tuple(info.dirty(), info.modified(), info.size());
    }; // info

    // Latch the file's modification time and size.
    auto before = info();

    // You shouldn't be able to append data to a foreign file.
    auto result = execute(append, ApplicationData(), data.data(), *file, data.size());
    EXPECT_EQ(result.errorOr(FILE_SUCCESS), FILE_READONLY);

    // Make sure the file's information hasn't changed.
    EXPECT_EQ(before, info());

    // You shouldn't be able to write data to a foreign file.
    EXPECT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 0, data.size()),
              FILE_READONLY);

    // Make sure the file's information hasn't changed.
    EXPECT_EQ(before, info());

    // You shouldn't be able to touch a foreign file.
    EXPECT_EQ(execute(touch, ApplicationData(), *file, 0l), FILE_READONLY);

    // Make sure the file's information hasn't changed.
    EXPECT_EQ(before, info());

    // You shouldn't be able to truncate a foreign file.
    auto truncated = execute(truncate, ApplicationData{}, *file, 0, 0ul);
    EXPECT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_READONLY);

    // Make sure the file's information hasn't changed.
    EXPECT_EQ(before, info());

    // You should be able to flush a file but it'll be a no-op.
    EXPECT_EQ(execute(flush, *file, false), FILE_SUCCESS);
}

TEST_F(FileServiceTests, in_memory_pin_cancel_on_client_logout_succeeds)
{
    // Create a client that we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // How long we'll pin contexts in memory.
    auto pinDuration = std::chrono::minutes(4);

    // Pin file contexts for some large period of time.
    client->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mFileContextReleaseDelay = pinDuration;
            return options;
        }());

    // Open a file so we have a context in memory.
    {
        // Open our test file for reading.
        auto file = client->fileOpen(mFileHandle);

        // Make sure the file was opened successfully.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    }

    // Note when we began logging the client out.
    auto began = std::chrono::steady_clock::now();

    // Log the client out.
    client->logout(false);

    // How long did it take for the client to log out?
    auto elapsed = std::chrono::steady_clock::now() - began;

    // Make sure we didn't have to wait for the pin to expire.
    EXPECT_LT(elapsed, pinDuration);
}

TEST_F(FileServiceTests, in_memory_pin_succeeds)
{
    // How long will we pin file contexts in memory?
    auto pinDuration = std::chrono::minutes(1);

    // Let the service know how long we want it to keep contexts in memory.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mFileContextReleaseDelay = pinDuration;
            return options;
        }());

    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Begin downloading the entire file.
    auto waiter = readOnce(std::move(*file), 0, mFileContent.size(), StreamReadTag{true});

    // Wait for the download to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure our read completed successfully.
    ASSERT_EQ(waiter.get().errorOr(FILE_SUCCESS), FILE_SUCCESS);
}

TEST_F(FileServiceTests, inactive_file_removed)
{
    // Create a file that we can remove.
    auto handle = mClient->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file so that the service is aware of it.
    ASSERT_EQ(mClient->fileOpen(*handle).errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can receive file events.
    auto observer = observe(mClient->fileService());

    // Remove the file from the cloud.
    observer.expect(FileRemoveEvent{*handle, FileID::from(*handle)});

    ASSERT_EQ(mClient->remove(*handle), API_OK);

    // Wait for the client to realize the file's been removed.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(*handle).errorOr(API_OK) == API_ENOENT;
        },
        mDefaultTimeout));

    EXPECT_EQ(mClient->get(*handle).errorOr(API_OK), API_ENOENT);

    if (HasFailure())
        return;

    // Make sure we received a removed event.
    EXPECT_TRUE(observer.satisfied(mDefaultTimeout));
}

TEST_F(FileServiceTests, info_directory_fails)
{
    // Can't get info about a directory.
    EXPECT_EQ(mClient->fileInfo("/z").errorOr(FILE_SERVICE_SUCCESS),
              FILE_SERVICE_FILE_IS_A_DIRECTORY);
}

TEST_F(FileServiceTests, info_succeeds)
{
    // Convenience.
    using std::chrono::seconds;

    // We should be able to get information about unmanaged files.
    auto info0 = mClient->fileInfo(mFileHandle);
    ASSERT_EQ(info0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Latch the file's access time.
    auto accessed = file->info().accessed();

    // Move time forward.
    std::this_thread::sleep_for(seconds(1));

    // Get our hands on the file's information.
    auto info1 = mClient->fileInfo(mFileHandle);
    ASSERT_EQ(info0, info1);

    // Make sure the file's access time hasn't changed.
    ASSERT_EQ(info1->accessed(), accessed);
}

TEST_F(FileServiceTests, open_directory_fails)
{
    // Can't open a directory.
    EXPECT_EQ(mClient->fileOpen("/z").errorOr(FILE_SERVICE_SUCCESS),
              FILE_SERVICE_FILE_IS_A_DIRECTORY);
}

TEST_F(FileServiceTests, open_file_succeeds)
{
    // We should be able to open a file.
    auto file = mClient->fileOpen(mFileHandle);
    EXPECT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // We should be able to get information about that file.
    auto fileInfo = mClient->fileInfo(mFileHandle);
    EXPECT_EQ(fileInfo.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Files are initially clean.
    ASSERT_FALSE(fileInfo->dirty());

    // Get our hands on the node's information.
    auto nodeInfo = mClient->get(mFileHandle);
    ASSERT_EQ(nodeInfo.errorOr(API_OK), API_OK);

    // Make sure the file's information matches the node's.
    EXPECT_EQ(fileInfo->id(), FileID::from(mFileHandle));
    EXPECT_EQ(fileInfo->modified(), nodeInfo->mModified);
    EXPECT_EQ(fileInfo->size(), static_cast<std::uint64_t>(nodeInfo->mSize));
}

TEST_F(FileServiceTests, open_unknown_fails)
{
    // Can't open a file that doesn't exist.
    EXPECT_EQ(mClient->fileOpen("/bogus").errorOr(FILE_SERVICE_SUCCESS),
              FILE_SERVICE_FILE_DOESNT_EXIST);
}

TEST_F(FileServiceTests, purge_foreign_file_succeeds)
{
    // Create a foreign client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log in the client.
    ASSERT_EQ(client->login(1), API_OK);

    // Get a link to mClient's test file.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Add mClient's test file to our foreign client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Open the test file, fetch its content and purge it from the service.
    {
        // Open the test file.
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Retrieve the file's data.
        ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

        // Mark the file as removed.
        ASSERT_EQ(execute(remove, *file, true), FILE_SUCCESS);
    }

    // Make sure the file's been purged from the service.
    ASSERT_EQ(client->fileOpen(*id).errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_FILE_DOESNT_EXIST);
}

// Check that the startup purge of removed files purges every removed file
// it can, keeps the removed files whose data it couldn't remove from storage,
// purges those too once their data can be removed and never touches a file
// that hasn't been removed.
//
// The test creates eight files, two of each of the following kinds:
// - Gone: removed, and the file's cache file is deleted before the service
//   starts.
// - Blocked: removed, and the file's cache file is replaced by a directory
//   that isn't empty, which the service can't unlink.
// - Removable: removed, and the file's cache file is left on disk.
// - Kept: not removed, and the file's cache file is left on disk.
//
// One file of each kind is a local file, which has a synthetic ID, and the
// other is a cloud file opened by handle, which doesn't. Only the synthetic
// IDs of purged files should ever be returned to the service's pool of free
// IDs.
//
// The test then proceeds as follows:
// 1. Log in, create the files and log out, keeping the session alive.
// 2. Mark every file but the kept files as removed directly in the database,
//    as if the service had stopped before it could purge them, and arrange
//    each file's cache file as described above.
// 3. Log in so that the service purges removed files as it starts, then log
//    out. Only the blocked and kept files should remain in the database and
//    on disk and only the synthetic IDs of the gone and removable files
//    should be free.
// 4. Replace each blocked file's directory with a regular file so that the
//    service can remove it.
// 5. Log in and out again. Only the kept files should remain in the database
//    and on disk and only the synthetic IDs of the gone, blocked and
//    removable files should be free.
TEST_F(FileServiceTests, purge_removed_files_on_startup_succeeds)
{
    // Convenience.
    namespace fs = std::filesystem;

    using common::Database;

    // What kinds of file are we creating?
    enum Kind : std::size_t
    {
        // Removed, cache file is already gone.
        GONE,
        // Removed, cache file can't be removed.
        BLOCKED,
        // Removed, cache file can be removed.
        REMOVABLE,
        // Not removed.
        KEPT,
        NUM_KINDS
    }; // Kind

    // How many files of each kind should we create?
    constexpr std::size_t count = 2;

    // What kind of file is the file at index?
    auto kindOf = [&](std::size_t index)
    {
        return static_cast<Kind>(index / count);
    }; // kindOf

    // Create a client we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Where is the service storing its database?
    const auto databasePath = client->fileService().databasePath();
    ASSERT_EQ(databasePath.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Create our files and figure out where their data is being stored.
    //
    // Every other file is a cloud file, which doesn't have a synthetic ID.
    FileIDVector ids;
    std::vector<fs::path> paths;

    // The files that should be in the database after the first purge and
    // the synthetic IDs that it should free.
    FileIDVector remainingIDs0;
    FileIDVector freedIDs0;

    // The same for the second purge.
    FileIDVector remainingIDs1;
    FileIDVector freedIDs1;

    for (std::size_t i = 0; i < count * NUM_KINDS; ++i)
    {
        const auto cloud = i % 2 != 0;
        const auto kind = kindOf(i);

        NodeHandle handle;

        // Upload a file for us to open.
        if (cloud)
        {
            auto uploaded = client->upload(randomBytes(512), randomName(), mRootHandle);
            ASSERT_EQ(uploaded.errorOr(API_OK), API_OK);

            handle = *uploaded;
        }

        auto file = cloud ? client->fileOpen(handle) : client->fileCreate();
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Only local files have synthetic IDs.
        const auto id = file->info().id();
        ASSERT_EQ(synthetic(id), !cloud);

        const auto path = client->fileService().userFilePath(id);
        ASSERT_EQ(path.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        ids.emplace_back(id);
        paths.emplace_back(Path(*path).path());

        // Kept files are never purged.
        if (kind == KEPT)
        {
            remainingIDs0.emplace_back(id);
            remainingIDs1.emplace_back(id);
            continue;
        }

        // Blocked files can't be purged until they're unblocked.
        if (kind == BLOCKED)
            remainingIDs0.emplace_back(id);
        else if (!cloud)
            freedIDs0.emplace_back(id);

        if (!cloud)
            freedIDs1.emplace_back(id);
    }

    // Retrieve the client's session token.
    const auto session = client->sessionToken();
    ASSERT_EQ(session.errorOr(API_OK), API_OK);

    // Log the client out, taking care to keep our session alive.
    ASSERT_EQ(client->logout(true), API_OK);

    // Mark every file but the kept files as removed behind the service's back.
    markRemovedInDatabase(*databasePath);

    {
        Database database(logger(), *databasePath);

        auto query = database.query();

        query = "update files set removed = 0 where id = :id";

        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            if (kindOf(i) != KEPT)
                continue;

            query.param(":id").set(ids[i]);
            query.execute();
            query.reset();
        }
    }

    for (std::size_t i = 0; i < paths.size(); ++i)
    {
        const auto& path = paths[i];
        const auto kind = kindOf(i);

        ASSERT_TRUE(fs::exists(path));

        // This file's cache file should be left on disk.
        if (kind == REMOVABLE || kind == KEPT)
            continue;

        ASSERT_TRUE(fs::remove(path));

        // This file's cache file can't be removed: a directory that isn't
        // empty can't be unlinked.
        if (kind == BLOCKED)
        {
            ASSERT_TRUE(fs::create_directories(path / "blocker"));
        }
    }

    // Log the client back in: the service purges what it can as it starts.
    ASSERT_EQ(client->login(*session), API_OK);

    // Log the client out again so that we can safely inspect the database.
    ASSERT_EQ(client->logout(true), API_OK);

    // Only the blocked and kept files should be in the database.
    EXPECT_THAT(idsInDatabase(*databasePath, "files"), UnorderedElementsAreArray(remainingIDs0));

    // Only the synthetic IDs of the purged files should be free for reuse.
    EXPECT_THAT(idsInDatabase(*databasePath, "file_ids"), UnorderedElementsAreArray(freedIDs0));

    for (std::size_t i = 0; i < paths.size(); ++i)
    {
        const auto kind = kindOf(i);

        // Only the blocked and kept files' data should be on disk.
        EXPECT_EQ(fs::exists(paths[i]), kind == BLOCKED || kind == KEPT);

        if (kind != BLOCKED)
            continue;

        // Make sure the service can remove this file's cache file.
        ASSERT_GT(fs::remove_all(paths[i]), 0u);
        ASSERT_TRUE(std::ofstream(paths[i]).is_open());
    }

    // Log the client back in: the service can now purge the blocked files.
    ASSERT_EQ(client->login(*session), API_OK);
    ASSERT_EQ(client->logout(true), API_OK);

    // Only the kept files should be in the database.
    EXPECT_THAT(idsInDatabase(*databasePath, "files"), UnorderedElementsAreArray(remainingIDs1));

    // Only the synthetic IDs of the purged files should be free for reuse.
    EXPECT_THAT(idsInDatabase(*databasePath, "file_ids"), UnorderedElementsAreArray(freedIDs1));

    // And only the kept files' data should be on disk.
    for (std::size_t i = 0; i < paths.size(); ++i)
        EXPECT_EQ(fs::exists(paths[i]), kindOf(i) == KEPT);
}

TEST_F(FileServiceTests, read_cancel_on_client_logout_succeeds)
{
    // Create a client that we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Open a file for reading.
    auto file = client->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the read doesn't complete before we logout the client.
    client->setDownloadSpeed(4096);

    // Kick off a read.
    auto waiter = read(std::move(*file), 512_KiB, 256_KiB, StreamReadTag{true});

    // Log out the client.
    EXPECT_EQ(client->logout(true), API_OK);

    // Wait for the read to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the read was cancelled.
    EXPECT_EQ(waiter.get().errorOr(FILE_SUCCESS), FILE_CANCELLED);
}

TEST_F(FileServiceTests, read_cancel_on_file_destruction_succeeds)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the read doesn't complete before the file's destroyed.
    mClient->setDownloadSpeed(4096);

    // Begin the read, taking care to drop our file reference.
    auto waiter = readOnce(std::move(*file), 768_KiB, 256_KiB, StreamReadTag{true});

    // Wait for the read to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the read was cancelled.
    EXPECT_EQ(waiter.get().errorOr(FILE_SUCCESS), FILE_CANCELLED);
}

TEST_F(FileServiceTests, read_external_succeeds)
{
    // Get a public link for our test directory.
    auto link = mClient->getPublicLink(mRootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Create a client responsible for accessing our test directory.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client into our test directory.
    ASSERT_EQ(client->login(*link), API_OK);

    // Retrieve our file's key data.
    auto keyData = client->keyData(mFileHandle, true);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Log out of the test directory.
    ASSERT_EQ(client->logout(false), API_OK);

    // Log client into a account distinct from mClient.
    ASSERT_EQ(client->login(1), API_OK);

    // Try and add the file to the client.
    auto id = client->fileService().add(mFileHandle, *keyData, mFileContent.size());
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and open the file.
    auto file = client->fileOpen(*id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and read the file's content.
    auto computed = execute(read, *file, 0, mFileContent.size(), StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure we read what we expected.
    ASSERT_TRUE(compare(*computed, mFileContent, 0, mFileContent.size()));
}

TEST_F(FileServiceTests, read_foreign_succeeds)
{
    // Create a new client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    // Get our test file's public link.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Add mClient's test file to client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Open the file.
    auto file = client->fileOpen(*id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and read the file's content.
    auto computed = execute(read, *file, 0, mFileContent.size(), StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure we've read what we expected.
    ASSERT_TRUE(compare(*computed, mFileContent, 0, mFileContent.size()));
}

TEST_F(FileServiceTests, read_jump_backwards_succeeds)
{
    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure our downlodas don't complete too quickly.
    mClient->setDownloadSpeed(16384);

    // Treat reads larger than 64K as a large read.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Don't align large reads on any boundary.
            options.mJumpBackwardAlignment = 0;

            // Don't begin a large read's range earlier than specified.
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider any read more than 3000ms ahead to be a "jump."
            options.mJumpForwardDistance = chrono::milliseconds{3000};

            // Consider reads larger than 64KiB "large."
            options.mImmediateDownloadThreshold = 1ul << 16;

            return options;
        }());

    // Begin a large read from the middle of the file.
    auto waiter0 = read(*file, 512_KiB, 64_KiB + 1, StreamReadTag{true});

    // Begin a couple small reads throughout the file.
    auto waiter1 = read(*file, 480_KiB, 4_KiB, StreamReadTag{true});
    auto waiter2 = read(*file, 472_KiB, 4_KiB, StreamReadTag{true});

    // Begin a new large read from earlier in the file.
    auto waiter3 = read(*file, 472_KiB, 64_KiB + 1, StreamReadTag{true});

    // Wait for our small reads to complete.
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Make sure our small reads completed successfully.
    auto result1 = waiter1.get();
    auto result2 = waiter2.get();

    EXPECT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(result2.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    EXPECT_TRUE(result1 && compare(*result1, mFileContent, 480_KiB, 4_KiB));
    EXPECT_TRUE(result2 && compare(*result2, mFileContent, 472_KiB, 4_KiB));

    // Let the client download as quickly as it can.
    mClient->setDownloadSpeed(0);

    // Wait for our large reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter3.wait_for(mDefaultTimeout), timeout);

    // Make sure our large reads completed successfully.
    auto result0 = waiter0.get();
    auto result3 = waiter3.get();

    EXPECT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(result3.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    EXPECT_TRUE(result0 && compare(*result0, mFileContent, 512_KiB, 64_KiB + 1));
    EXPECT_TRUE(result3 && compare(*result3, mFileContent, 472_KiB, 64_KiB + 1));

    // Wait for all downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have one large contiguous range.
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(472_KiB, mFileContent.size())));
}

TEST_F(FileServiceTests, read_jump_forward_succeeds)
{
    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure our downlodas don't complete too quickly.
    mClient->setDownloadSpeed(16384);

    // Treat reads larger than 64K as a large read.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Don't align large reads on any boundary.
            options.mJumpBackwardAlignment = 0;

            // Don't begin a large read's range earlier than specified.
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider any read more than 30ms ahead to be a "jump."
            options.mJumpForwardDistance = chrono::milliseconds{30};

            // Consider reads larger than 64KiB "large."
            options.mImmediateDownloadThreshold = 1ul << 16;

            return options;
        }());

    // Begin a large read from the start of the file.
    auto waiter0 = read(*file, 0, 64_KiB + 1, StreamReadTag{true});

    // Begin several small reads throughout the file.
    auto waiter1 = read(*file, 256_KiB, 4_KiB, StreamReadTag{true});
    auto waiter2 = read(*file, 384_KiB, 4_KiB, StreamReadTag{true});

    // Begin a new large read from later in the file.
    auto waiter3 = read(*file, 128_KiB + 1, 64_KiB + 1, StreamReadTag{true});

    // Wait for our earlier reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Our first read should be considered cancelled.
    //
    // This is because we "jumped" forward in the file and the original read
    // couldn't be satisfied by any remaining downloads.
    EXPECT_EQ(waiter0.get().errorOr(FILE_SUCCESS), FILE_CANCELLED);

    // Both of our small reads should've succeeeded.
    auto result1 = waiter1.get();
    auto result2 = waiter2.get();

    EXPECT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(result2.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    EXPECT_TRUE(!result1 || compare(*result1, mFileContent, 256_KiB, 4_KiB));
    EXPECT_TRUE(!result2 || compare(*result2, mFileContent, 384_KiB, 4_KiB));

    // Let the client download as fast as it likes.
    mClient->setDownloadSpeed(0);

    // Wait for our second large read to complete.
    ASSERT_NE(waiter3.wait_for(mDefaultTimeout), timeout);

    // Our second large read should've succeeded.
    auto result3 = waiter3.get();

    ASSERT_EQ(result3.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result3, mFileContent, 128_KiB + 1, 64_KiB + 1));

    // Wait for any downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have one large contiguous range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(128_KiB + 1, mFileContent.size())));
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

// Holds every storage download request that begins at one of the given
// offsets: the request is reported as in flight but never sent, so the
// download it belongs to stays in progress for as long as the test needs.
//
// The tests below need a large download to still be running while other
// reads are issued against it. Capping the download speed can't guarantee
// that: the cap is enforced against a speed meter that is only fed once a
// direct read delivers data, so a fresh request can complete before the cap
// ever bites. Holding the request removes the dependency on network speed.
//
// After release() the SDK retries the held request on its own: the direct
// read times out after DirectReadSlot::TIMEOUT_DS with no data, the file
// service answers with a retry (see FileContext::DownloadContext::failed)
// and the next request passes through the hook untouched.
class ScopedHeldDownloads
{
public:
    explicit ScopedHeldDownloads(std::vector<m_off_t> offsets):
        mHeld(std::make_shared<std::atomic<bool>>(true))
    {
        globalMegaTestHooks.onHttpReqPost = [offsets, held = mHeld](HttpReq* req)
        {
            // Released, or not a storage download request.
            if (!held->load() || req->type != REQ_BINARY ||
                req->posturl.find("/dl/") == std::string::npos)
                return false;

            // Not one of the downloads we want to hold.
            if (std::find(offsets.begin(), offsets.end(), req->pos) == offsets.end())
                return false;

            // Report the request as in flight without ever sending it.
            req->lastdata = Waiter::ds;
            req->status = REQ_INFLIGHT;

            return true;
        };
    }

    ~ScopedHeldDownloads()
    {
        // Remove our hook so it can't affect other tests.
        globalMegaTestHooks = MegaTestHooks();
    }

    // Let held downloads proceed on the SDK's next retry.
    void release()
    {
        mHeld->store(false);
    }

private:
    // Shared with the hook, which runs on the client's thread.
    std::shared_ptr<std::atomic<bool>> mHeld;
}; // ScopedHeldDownloads

// Parameters for a read that begins in the gap just before a cached block
// sitting directly in front of the large download.
struct GapReadParameters
{
    // How much data the read asks for.
    std::uint64_t mLength;

    // Where the read ends, used to name the test instance.
    const char* mName;
}; // GapReadParameters

// Lets gtest describe the parameters in test listings and failure messages.
static void PrintTo(const GapReadParameters& parameters, std::ostream* stream)
{
    *stream << parameters.mName << " (" << parameters.mLength << " bytes)";
}

// Reads that begin less than one threshold before cached data but more than
// one threshold before the large download the cached data adjoins.
class FileServiceGapReadTests:
    public FileServiceTests,
    public ::testing::WithParamInterface<GapReadParameters>
{}; // FileServiceGapReadTests

TEST_P(FileServiceGapReadTests, read_large_gap_before_adjacent_cache_succeeds)
{
    // A viewer streams from the middle of the file while a small read has
    // cached a block directly in front of the large download. The viewer
    // then seeks back to just before that block and reads past the large
    // read threshold. The read begins less than one threshold before cached
    // data but more than one threshold before the download itself, so it is
    // neither a jump nor covered by the download: the gap must be fetched.
    //
    // Depending on the parameters the read ends inside the cached block or
    // runs through it into the large download.

    // Convenience.
    const auto length = GetParam().mLength;

    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Treat reads larger than 64K as a large read.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Don't align large reads on any boundary.
            options.mJumpBackwardAlignment = 0;

            // Don't begin a large read's range earlier than specified.
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider reads larger than 64KiB "large."
            options.mImmediateDownloadThreshold = 1ul << 16;

            return options;
        }());

    // Hold the large download so it stays in progress until we let it go.
    ScopedHeldDownloads hold{{512_KiB}};

    // Begin a large read from the middle of the file.
    auto waiter0 = read(*file, 512_KiB, 64_KiB + 1, StreamReadTag{true});

    // Begin a small read just before the large download.
    //
    // The small download is extended to 64KiB and so caches [472KiB, 536KiB).
    auto waiter1 = read(*file, 472_KiB, 4_KiB, StreamReadTag{true});

    // Wait for our small read to complete.
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure our small read completed successfully.
    auto result1 = waiter1.get();

    EXPECT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(result1 && compare(*result1, mFileContent, 472_KiB, 4_KiB));

    // Wait until the cached block sits directly in front of the large download.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return contains({FileRange(472_KiB, 512_KiB)}, toSet(file->ranges()));
        },
        mDefaultTimeout));

    // The large download should still be in progress.
    ASSERT_TRUE(contains({FileRange(512_KiB, mFileContent.size())}, toSet(file->downloading())));

    // Seek back to 56KiB before the cached block and read past the threshold.
    auto waiter2 = read(*file, 416_KiB, length, StreamReadTag{true});

    // Let the large download go: the read's tail may lie inside its range.
    // The read has already been classified by now, so this doesn't change
    // what the test exercises.
    hold.release();

    // Wait for the read to complete.
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Make sure the read completed successfully.
    auto result2 = waiter2.get();

    ASSERT_EQ(result2.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result2, mFileContent, 416_KiB, length));

    // Wait for our large read to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);

    // Make sure our large read completed successfully.
    auto result0 = waiter0.get();

    EXPECT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(result0 && compare(*result0, mFileContent, 512_KiB, 64_KiB + 1));

    // Wait for all downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // Everything from our earliest read onwards should be on disk.
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(416_KiB, mFileContent.size())));
}

// The read ends at 480KiB + 1, inside the cached block, or at 544KiB + 1,
// inside the large download's range.
INSTANTIATE_TEST_SUITE_P(FileService,
                         FileServiceGapReadTests,
                         ::testing::Values(GapReadParameters{64_KiB + 1, "ending_in_cache"},
                                           GapReadParameters{128_KiB + 1, "ending_in_download"}),
                         [](const ::testing::TestParamInfo<GapReadParameters>& info)
                         {
                             return std::string(info.param.mName);
                         });

TEST_F(FileServiceTests, read_large_follow_ups_from_two_streams_succeeds)
{
    // Two viewers stream the same file. Viewer B streams from the middle of
    // the file while viewer A's follow-up read, which isn't a jump candidate,
    // arrives for the start of the file: nothing on disk or in progress covers
    // it and the download in progress will never reach it, so it must be
    // replaced by one that does. Viewer B's next follow-up read is then far
    // ahead of the new download's progress: it must wait for that download
    // rather than steal it back, otherwise A and B would keep cancelling each
    // other's download.
    //
    // Both downloads are held while the reads are issued so that what the
    // test observes doesn't depend on how fast the storage servers answer.

    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Treat reads larger than 64K as a large read.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Don't align large reads on any boundary.
            options.mJumpBackwardAlignment = 0;

            // Don't begin a large read's range earlier than specified.
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider reads larger than 64KiB "large."
            options.mImmediateDownloadThreshold = 1ul << 16;

            return options;
        }());

    // Hold the download B starts at 512KiB and the one A's follow-up replaces
    // it with at the start of the file.
    ScopedHeldDownloads hold{{0, 512_KiB}};

    // Viewer B begins streaming from the middle of the file.
    auto waiter0 = read(*file, 512_KiB, 64_KiB + 1, StreamReadTag{true});

    // A large download should be running from 512KiB to the end of the file.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return contains({FileRange(512_KiB, mFileContent.size())}, toSet(file->downloading()));
        },
        mDefaultTimeout));

    // Viewer A's large follow-up read arrives for the start of the file.
    auto waiter1 = read(*file, 0, 64_KiB + 1, StreamReadTag{false});

    // It must replace the large download with one running from the start of
    // the file: that download becomes the only one left in progress.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            auto downloading = file->downloading();

            return downloading.size() == 1 &&
                   contains({FileRange(0, mFileContent.size())}, toSet(downloading));
        },
        mDefaultTimeout));

    // Viewer B continues where it left off, far ahead of the new download.
    auto waiter2 = read(*file, 512_KiB + 64_KiB + 1, 64_KiB + 1, StreamReadTag{false});

    // The download is held so B's read can't have completed.
    EXPECT_EQ(waiter2.wait_for(chrono::seconds(1)), timeout);

    // And B's read must not have replaced the download in progress.
    ASSERT_TRUE(contains({FileRange(0, mFileContent.size())}, toSet(file->downloading())));

    // Let the download go.
    hold.release();

    // Wait for every read to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Make sure B's first read completed successfully.
    auto result0 = waiter0.get();

    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result0, mFileContent, 512_KiB, 64_KiB + 1));

    // Make sure A's follow-up read completed successfully.
    auto result1 = waiter1.get();

    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result1, mFileContent, 0, 64_KiB + 1));

    // Make sure B's follow-up read completed successfully.
    auto result2 = waiter2.get();

    ASSERT_EQ(result2.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result2, mFileContent, 512_KiB + 64_KiB + 1, 64_KiB + 1));

    // Wait for all downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // The whole file should be on disk.
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(0, mFileContent.size())));
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_succeeds)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Nothing has been verified yet.
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);

    // The file's content should be entirely on disk and verified.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, mFileContent.size())));
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
    ASSERT_FALSE(file->info().dirty());

    // And it should be readable.
    auto result = execute(read, *file, 0, mFileContent.size(), NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, mFileContent);
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_empty_file_succeeds)
{
    // Upload an empty file.
    auto handle = mClient->upload(std::string(), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Record what the verified fetch downloads.
    const auto scopedRecording = scopedPartialDownloadRecord();

    // Empty files have nothing to verify.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
    ASSERT_TRUE(PartialDownloadRecorder::instance().snapshot().empty());
}

TEST_F(FileServiceTests, fetch_verified_second_time_downloads_nothing)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // A second verified fetch shouldn't need to download anything.
    const auto scopedRecording = scopedPartialDownloadRecord();

    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_TRUE(PartialDownloadRecorder::instance().snapshot().empty());
}

TEST_F(FileServiceTests, fetch_verified_downloads_only_gaps)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Download exactly what's asked for and never merge gaps.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMaximumGapDistance = 0;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Cache a couple of ranges.
    auto result0 = execute(read, *file, 256_KiB, 256_KiB, StreamReadTag{true});
    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    auto result1 = execute(read, *file, 768_KiB, 128_KiB, StreamReadTag{true});
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(256_KiB, 512_KiB), FileRange(768_KiB, 896_KiB)));

    // Record what the verified fetch downloads.
    const auto scopedRecording = scopedPartialDownloadRecord();

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);

    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Only the gaps should have been downloaded.
    std::vector<PartialDownloadRecorder::Call> expected = {{mFileHandle, 256_KiB, 0},
                                                           {mFileHandle, 256_KiB, 512_KiB},
                                                           {mFileHandle, 128_KiB, 896_KiB}};

    ASSERT_THAT(PartialDownloadRecorder::instance().snapshot(),
                UnorderedElementsAreArray(expected));
}

TEST_F(FileServiceTests, fetch_verified_coalesces_concurrent_requests)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Slow the download so all of our requests are in flight together.
    mClient->setDownloadSpeed(262144);

    // Record what the verified fetches download.
    const auto scopedRecording = scopedPartialDownloadRecord();

    // Issue several verified fetches at once.
    auto waiter0 = fetchVerified(*file);
    auto waiter1 = fetchVerified(*file);
    auto waiter2 = fetchVerified(*file);

    // All of them should succeed.
    for (auto* waiter: {&waiter0, &waiter1, &waiter2})
    {
        ASSERT_NE(waiter->wait_for(mDefaultTimeout), timeout);
        ASSERT_EQ(waiter->get(), FILE_SUCCESS);
    }

    // Restore the client's download speed.
    mClient->setDownloadSpeed(0);

    // They should have shared a single download.
    ASSERT_THAT(PartialDownloadRecorder::instance().snapshot(),
                ElementsAre(PartialDownloadRecorder::Call{mFileHandle, mFileContent.size(), 0}));

    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_skips_verification_when_dirty)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Modify the file locally.
    auto content = randomBytes(4_KiB);

    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 0, 4_KiB), FILE_SUCCESS);
    ASSERT_TRUE(file->info().dirty());

    // Modified content can't be verified: the fetch completes without verifying.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);

    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 512_KiB)));
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_F(FileServiceTests, fetch_verified_reset_by_write)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Writing to the file alters its content.
    auto content = randomBytes(4_KiB);

    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 0, 4_KiB), FILE_SUCCESS);

    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Modified content can't be verified: the fetch completes without verifying.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_F(FileServiceTests, fetch_verified_reset_by_truncate)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Truncating the file alters its content.
    auto result = execute(truncate, ApplicationData(), *file, 0, 256_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Modified content can't be verified: the fetch completes without verifying.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_F(FileServiceTests, fetch_verified_reset_by_touch)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Touching the file marks it as modified.
    ASSERT_EQ(execute(touch, ApplicationData(), *file, now() + 5), FILE_SUCCESS);

    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Modified content can't be verified: the fetch completes without verifying.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_reverifies_after_reclaim)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Reclaim the file's storage.
    auto reclaimed = execute(reclaim, *file);
    ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Content that's no longer on disk can't be considered verified.
    ASSERT_TRUE(file->ranges().empty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // The content must be fetched and verified again.
    const auto scopedRecording = scopedPartialDownloadRecord();

    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);

    ASSERT_FALSE(PartialDownloadRecorder::instance().snapshot().empty());
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, mFileContent.size())));
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
}

TEST_F(FileServiceTests, fetch_verified_after_flush_is_verified)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Modify the file locally.
    auto content = randomBytes(128_KiB);

    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 128_KiB, 128_KiB),
              FILE_SUCCESS);
    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Flush our modifications to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);
    ASSERT_FALSE(file->info().dirty());

    // The uploaded content is exactly what the new node's MAC covers.
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Make sure our updated file's in the cloud.
    auto newHandle = file->info().handle();

    ASSERT_NE(newHandle, *handle);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(newHandle);
        },
        mDefaultTimeout));

    // Accessing the file needs neither a download nor a verification.
    {
        const auto scopedRecording = scopedPartialDownloadRecord();

        ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
        ASSERT_TRUE(PartialDownloadRecorder::instance().snapshot().empty());
    }

    // Drop the file's content so it must be verified against the new node's key.
    auto reclaimed = execute(reclaim, *file);
    ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // And the content we get back is what we flushed.
    auto result = execute(read, *file, 128_KiB, 128_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content);
}

TEST_F(FileServiceTests, fetch_verified_state_persists)
{
    // Create a new client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    // Retrieve public link for our test file.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Add mClient's test file to client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    client->fileService().serviceOptions(DefaultOptions);

    {
        // Open the file.
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Fetch and verify the file's content.
        ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
        ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
    }

    // Where is the service storing its database?
    const auto databasePath = client->fileService().databasePath();
    ASSERT_EQ(databasePath.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Save the client's session.
    auto sessionToken = client->sessionToken();
    ASSERT_EQ(sessionToken.errorOr(API_OK), API_OK);

    // Log out the client, keeping its cache.
    ASSERT_EQ(client->logout(true), API_OK);

    // The verification should have been persisted.
    ASSERT_TRUE(verifiedInDatabase(*databasePath, *id));

    // Log the client back in, resuming the prior session.
    ASSERT_EQ(client->login(*sessionToken), API_OK);

    // The file should be remembered as verified.
    {
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

        // So accessing it needs neither a download nor a verification.
        const auto scopedRecording = scopedPartialDownloadRecord();

        ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
        ASSERT_TRUE(PartialDownloadRecorder::instance().snapshot().empty());
    }

    // Log the client out for real this time.
    ASSERT_EQ(client->logout(false), API_OK);
}

TEST_F(FileServiceTests, fetch_verified_fails_on_mac_mismatch)
{
    // Get a public link for our test directory.
    auto link = mClient->getPublicLink(mRootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Create a client responsible for accessing our test directory.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client into our test directory.
    ASSERT_EQ(client->login(*link), API_OK);

    // Retrieve our file's key data.
    auto keyData = client->keyData(mFileHandle, true);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Log out of the test directory.
    ASSERT_EQ(client->logout(false), API_OK);

    // Log client into a account distinct from mClient.
    ASSERT_EQ(client->login(1), API_OK);

    // Corrupt the MAC stored in the key without disturbing the key or IV.
    //
    // The first sixteen bytes of a node key are the AES key XORed with the
    // IV and MAC so a bit flipped in the MAC must also be flipped in the
    // corresponding key byte for decryption to remain intact.
    auto corrupted = *keyData;

    ASSERT_EQ(corrupted.mKeyAndIV.size(), static_cast<std::size_t>(FILENODEKEYLENGTH));

    corrupted.mKeyAndIV[8] ^= 0x01;
    corrupted.mKeyAndIV[24] ^= 0x01;

    // Add the file to the client using our corrupted key.
    auto id = client->fileService().add(mFileHandle, corrupted, mFileContent.size());
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    client->fileService().serviceOptions(DefaultOptions);

    {
        // Open the file.
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Verification should fail and the content we can't trust be discarded.
        ASSERT_EQ(execute(fetchVerified, *file), FILE_INTEGRITY_FAILURE);
        ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

        // The reclaim runs once the fetch has released the file.
        ASSERT_TRUE(waitFor(
            [&]()
            {
                return file->ranges().empty();
            },
            mDefaultTimeout));

        // A further verified fetch downloads the file again and fails again.
        const auto scopedRecording = scopedPartialDownloadRecord();

        ASSERT_EQ(execute(fetchVerified, *file), FILE_INTEGRITY_FAILURE);
        ASSERT_FALSE(PartialDownloadRecorder::instance().snapshot().empty());
        ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
    }

    // Where is the service storing its database?
    const auto databasePath = client->fileService().databasePath();
    ASSERT_EQ(databasePath.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Save the client's session.
    auto sessionToken = client->sessionToken();
    ASSERT_EQ(sessionToken.errorOr(API_OK), API_OK);

    // Log out the client, keeping its cache.
    ASSERT_EQ(client->logout(true), API_OK);

    // Nothing has been persisted as verified.
    ASSERT_FALSE(verifiedInDatabase(*databasePath, *id));

    // Log the client back in, resuming the prior session.
    ASSERT_EQ(client->login(*sessionToken), API_OK);

    // The file is checked again on its next access.
    {
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
        ASSERT_EQ(execute(fetchVerified, *file), FILE_INTEGRITY_FAILURE);
    }

    // Log the client out for real this time.
    ASSERT_EQ(client->logout(false), API_OK);
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_recovers_from_corrupted_cache)
{
    // Upload content so we have a file whose cache we can safely corrupt.
    auto content = randomBytes(512_KiB);
    auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Cache the whole file without verifying it.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, content.size())));
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Corrupt a byte of the cached content behind the service's back.
    const auto path = mClient->fileService().userFilePath(file->info().id());
    ASSERT_EQ(path.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    {
        std::fstream stream(Path(*path).path(), std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(stream);

        const char byte = static_cast<char>(~content[4096]);

        stream.seekp(4096);
        stream.write(&byte, 1);
        ASSERT_TRUE(stream);
    }

    // Verification fails and the corrupted content is discarded.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_INTEGRITY_FAILURE);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            return file->ranges().empty();
        },
        mDefaultTimeout));

    // The next verified fetch downloads the file again and succeeds.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    auto result = execute(read, *file, 0, content.size(), NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content);
}

TEST_F(FileServiceTests, fetch_verified_new_version_starts_unverified)
{
    // Upload a file and verify its content.
    auto name = randomName();
    auto content0 = randomBytes(512_KiB);

    auto handle0 = mClient->upload(content0, name, mRootHandle);
    ASSERT_EQ(handle0.errorOr(API_OK), API_OK);

    auto file0 = mClient->fileOpen(*handle0);
    ASSERT_EQ(file0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    ASSERT_EQ(execute(fetchVerified, *file0), FILE_SUCCESS);
    ASSERT_EQ(file0->info().verification(), FileVerification::VERIFIED);

    // Upload a new version of the file.
    auto content1 = randomBytes(512_KiB);

    auto handle1 = mClient->upload(content1, name, mRootHandle);
    ASSERT_EQ(handle1.errorOr(API_OK), API_OK);
    ASSERT_NE(*handle1, *handle0);

    // The new version is a distinct file that starts out unverified.
    auto file1 = mClient->fileOpen(*handle1);
    ASSERT_EQ(file1.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    ASSERT_NE(file1->info().id(), file0->info().id());
    ASSERT_EQ(file1->info().verification(), FileVerification::UNVERIFIED);

    // Its content is fetched and verified against the new node's key.
    ASSERT_EQ(execute(fetchVerified, *file1), FILE_SUCCESS);
    ASSERT_EQ(file1->info().verification(), FileVerification::VERIFIED);

    auto result = execute(read, *file1, 0, 512_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content1);

    // The previous version is untouched.
    ASSERT_FALSE(file0->info().removed());
    ASSERT_EQ(file0->info().verification(), FileVerification::VERIFIED);

    result = execute(read, *file0, 0, 512_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content0);
}

TEST_F(FileServiceTests, read_verified_fetches_and_verifies_first)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Nothing has been verified yet.
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Read a little of the file, requiring its content to be verified first.
    auto result = execute(readVerified, *file, 0, 4_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_FALSE(result->empty());
    ASSERT_TRUE(compare(*result, mFileContent, 0, result->size()));

    // The whole file was fetched and verified before the read was served.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, mFileContent.size())));
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
    ASSERT_FALSE(file->info().dirty());
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, read_verified_reverifies_after_reclaim)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch and verify the file's content.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Discard the content, as a reclaim running between the fetch and a
    // read would.
    auto reclaimed = execute(reclaim, *file);
    ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(file->ranges().empty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // A verified read finds the file unverified when it executes and has the
    // content fetched and verified again rather than streaming it.
    const auto scopedRecording = scopedPartialDownloadRecord();

    auto result = execute(readVerified, *file, 0, 4_KiB);
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_FALSE(result->empty());
    ASSERT_TRUE(compare(*result, mFileContent, 0, result->size()));

    ASSERT_FALSE(PartialDownloadRecorder::instance().snapshot().empty());
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, mFileContent.size())));
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, read_verified_fails_on_mac_mismatch)
{
    // Get a public link for our test directory.
    auto link = mClient->getPublicLink(mRootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Create a client responsible for accessing our test directory.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client into our test directory.
    ASSERT_EQ(client->login(*link), API_OK);

    // Retrieve our file's key data.
    auto keyData = client->keyData(mFileHandle, true);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Log out of the test directory.
    ASSERT_EQ(client->logout(false), API_OK);

    // Log client into a account distinct from mClient.
    ASSERT_EQ(client->login(1), API_OK);

    // Corrupt the MAC stored in the key without disturbing the key or IV.
    auto corrupted = *keyData;
    ASSERT_EQ(corrupted.mKeyAndIV.size(), static_cast<std::size_t>(FILENODEKEYLENGTH));
    corrupted.mKeyAndIV[8] ^= 0x01;
    corrupted.mKeyAndIV[24] ^= 0x01;

    // Add the file to the client using our corrupted key.
    auto id = client->fileService().add(mFileHandle, corrupted, mFileContent.size());
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    client->fileService().serviceOptions(DefaultOptions);

    {
        // Open the file.
        auto file = client->fileOpen(*id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // The read fails rather than serving content that can't be trusted.
        auto result = execute(readVerified, *file, 0, 4_KiB);
        ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_INTEGRITY_FAILURE);
        ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

        // And the content is discarded once the fetch has released the file.
        ASSERT_TRUE(waitFor(
            [&]()
            {
                return file->ranges().empty();
            },
            mDefaultTimeout));
    }

    // Save the client's session.
    auto sessionToken = client->sessionToken();
    ASSERT_EQ(sessionToken.errorOr(API_OK), API_OK);

    // Log out the client, keeping its cache.
    ASSERT_EQ(client->logout(true), API_OK);

    // Log the client back in, resuming the prior session.
    ASSERT_EQ(client->login(*sessionToken), API_OK);

    // Log the client out for real this time.
    ASSERT_EQ(client->logout(false), API_OK);
}

TEST_F(FileServiceTests, write_verified_fetches_and_verifies_first)
{
    // Upload content so we have a file we can safely modify.
    auto content = randomBytes(512_KiB);

    auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Overwrite the start of the file, requiring its content to be verified first.
    auto data = randomBytes(4_KiB);

    ASSERT_EQ(
        execute(write, ApplicationData(), data.data(), *file, FILE_WRITE_FLAG_VERIFY, 0, 4_KiB),
        FILE_SUCCESS);

    // The whole file was fetched before the write landed on it.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 512_KiB)));
    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // And the content reflects both.
    content.replace(0, 4_KiB, data);

    auto result = execute(read, *file, 0, 512_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content);
}

TEST_F(FileServiceTests, append_verified_fetches_and_verifies_first)
{
    // Upload content so we have a file we can safely modify.
    auto content = randomBytes(512_KiB);

    auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Append to the file, requiring its content to be verified first.
    auto data = randomBytes(4_KiB);

    auto appended = execute(appendVerified, ApplicationData(), data.data(), *file, 4_KiB);
    ASSERT_EQ(appended.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(appended->mOffset, 512_KiB);
    ASSERT_EQ(appended->mLength, 4_KiB);

    // The whole file was fetched before the data was appended to it.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 516_KiB)));
    ASSERT_EQ(file->info().size(), 516_KiB);
    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // And the content reflects both.
    content.append(data);

    auto result = execute(read, *file, 0, 516_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content);
}

TEST_F(FileServiceTests, truncate_verified_fetches_and_verifies_first)
{
    // Upload content so we have a file we can safely modify.
    auto content = randomBytes(512_KiB);

    auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Shrink the file, requiring its content to be verified first.
    auto truncated =
        execute(truncate, ApplicationData(), *file, FILE_TRUNCATE_FLAG_VERIFY, 256_KiB);
    ASSERT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(truncated->mNewSize, 256_KiB);
    ASSERT_EQ(truncated->mOldSize, 512_KiB);

    // The whole file was fetched before it was truncated.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 256_KiB)));
    ASSERT_EQ(file->info().size(), 256_KiB);
    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // And the content is what remains of the original.
    auto result = execute(read, *file, 0, 256_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content.substr(0, 256_KiB));
}

TEST_F(FileServiceTests, touch_verified_fetches_and_verifies_first)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Touch the file, requiring its content to be verified first.
    const auto modified = now() + 5;

    ASSERT_EQ(execute(touchVerified, ApplicationData(), *file, modified), FILE_SUCCESS);

    // The whole file was fetched and verified before the touch landed on it.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 512_KiB)));
    ASSERT_EQ(file->info().modified(), modified);
    ASSERT_TRUE(file->info().dirty());
}

TEST_F(FileServiceTests, touch_verified_fails_on_corrupted_cache)
{
    // Upload content so we have a file whose cache we can safely corrupt.
    auto content = randomBytes(512_KiB);

    auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Cache the whole file without verifying it.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, content.size())));

    // Corrupt a byte of the cached content behind the service's back.
    const auto path = mClient->fileService().userFilePath(file->info().id());
    ASSERT_EQ(path.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    {
        std::fstream stream(Path(*path).path(), std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(stream);

        const char byte = static_cast<char>(~content[4096]);

        stream.seekp(4096);
        stream.write(&byte, 1);
        ASSERT_TRUE(stream);
    }

    // The touch fails rather than modifying content that can't be trusted.
    const auto modified = file->info().modified();

    ASSERT_EQ(execute(touchVerified, ApplicationData(), *file, modified + 5),
              FILE_INTEGRITY_FAILURE);

    // The file is untouched, still clean, and its content has been discarded.
    ASSERT_EQ(file->info().modified(), modified);
    ASSERT_FALSE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return file->ranges().empty();
        },
        mDefaultTimeout));
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, fetch_verified_blocks_write_until_verified)
{
    // Upload content so we have a file we can safely modify.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Hold the file's download so the verified fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a verified fetch.
    auto waiter0 = fetchVerified(*file);

    // Try and modify the file while the fetch is in progress.
    auto content = randomBytes(4_KiB);
    auto waiter1 = write(ApplicationData(), content.data(), *file, 0, 0, 4_KiB);

    // Neither should complete while the download is held.
    ASSERT_EQ(waiter0.wait_for(std::chrono::seconds(2)), timeout);
    ASSERT_EQ(waiter1.wait_for(std::chrono::seconds(0)), timeout);

    // Let the download go.
    hold.release();

    // The fetch should complete first and successfully.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter0.get(), FILE_SUCCESS);

    // And then the write.
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter1.get(), FILE_SUCCESS);

    // The write dirtied the file and invalidated its verification.
    ASSERT_TRUE(file->info().dirty());
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // And the file's content reflects both.
    auto result = execute(read, *file, 0, 4_KiB, NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(*result, content);
}

TEST_F(FileServiceTests, fetch_verified_joins_plain_fetch_in_progress)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Record what gets downloaded.
    const auto scopedRecording = scopedPartialDownloadRecord();

    // Hold the file's download so the plain fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a plain fetch.
    auto plain = fetch(*file);

    // Wait until its download has been issued.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return !PartialDownloadRecorder::instance().snapshot().empty();
        },
        mDefaultTimeout));

    // Begin a verified fetch while the plain fetch is in progress.
    auto verified = fetchVerified(*file);

    // It shouldn't complete while the download is held.
    ASSERT_EQ(verified.wait_for(std::chrono::seconds(2)), timeout);

    // Let the download go.
    hold.release();

    // Both fetches should complete successfully.
    ASSERT_NE(plain.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(plain.get(), FILE_SUCCESS);

    ASSERT_NE(verified.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(verified.get(), FILE_SUCCESS);

    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // The verified fetch joined the plain fetch's download.
    ASSERT_EQ(PartialDownloadRecorder::instance().snapshot().size(), 1u);
}

TEST_F(FileServiceTests, fetch_verified_cancelled_on_file_removal)
{
    // Upload content so we have a file we can safely remove.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Hold the file's download so the verified fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a verified fetch.
    auto waiter = fetchVerified(*file);

    // It shouldn't complete while the download is held.
    ASSERT_EQ(waiter.wait_for(std::chrono::seconds(2)), timeout);

    // Removing the file from the service cancels the verification.
    ASSERT_EQ(execute(remove, *file, true), FILE_SUCCESS);

    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);
}

TEST_F(FileServiceTests, fetch_verified_cancelled_when_removed_in_cloud)
{
    // Upload content so we have a file we can safely remove.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Hold the file's download so the verified fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a verified fetch.
    auto waiter = fetchVerified(*file);

    // It shouldn't complete while the download is held.
    ASSERT_EQ(waiter.wait_for(std::chrono::seconds(2)), timeout);

    // Remove the file from the cloud while the fetch is in progress.
    ASSERT_EQ(mClient->remove(*handle), API_OK);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            return file->info().removed();
        },
        mDefaultTimeout));

    // Purging the node aborts its direct reads, which cancels the
    // verification without waiting for the held download.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);

    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Let any download go.
    hold.release();

    // The file can't be fetched again, let alone verified.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_REMOVED);
}

TEST_F(FileServiceTests, fetch_verified_cancelled_on_file_destruction)
{
    // Upload content so we have a file we can safely mess with.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file we uploaded.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Hold the file's download so the verified fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a verified fetch, handing our only reference to the file over.
    auto waiter = fetchVerified(std::move(*file));

    // Destroying the file cancels the verification.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);
}

TEST_F(FileServiceTests, fetch_verified_cancelled_on_client_logout)
{
    // Create a client that we can safely logout.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Upload content so we have a file we can safely mess with.
    auto handle = client->upload(randomBytes(512_KiB), randomName(), "/z");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    client->fileService().serviceOptions(DefaultOptions);

    // Open the file we uploaded.
    auto file = client->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Hold the file's download so the verified fetch stays in progress.
    ScopedHeldDownloads hold{{0}};

    // Begin a verified fetch.
    auto waiter = fetchVerified(std::move(*file));

    // Give the File Service a little time to begin the fetch.
    std::this_thread::sleep_for(std::chrono::milliseconds(256));

    // Log out the client.
    EXPECT_EQ(client->logout(true), API_OK);

    // The verification should have been cancelled.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
    ASSERT_EQ(waiter.get(), FILE_CANCELLED);
}

TEST_F(FileServiceTests, fetch_verified_fails_on_local_read_error)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Where is the service storing the file's content?
    const auto path = mClient->fileService().userFilePath(file->info().id());
    ASSERT_EQ(path.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Shrink the cache file once the first chunk has been hashed so the
    // next chunk can't be read.
    globalMegaTestHooks.onMacGenerationChunkRead = [path = Path(*path).path()](m_off_t)
    {
        std::error_code error;

        std::filesystem::resize_file(path, 64_KiB, error);
    };

    // Verification can't complete.
    ASSERT_EQ(execute(fetchVerified, *file), FILE_FAILED);
    ASSERT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Remove our hook so it can't affect other tests.
    globalMegaTestHooks = MegaTestHooks();
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, read_large_succeeds)
{
    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Treat reads larger than 128KiB as a large read.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Don't align range to any boundary.
            options.mJumpBackwardAlignment = 0;

            // Don't begin the range earlier than specified.
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider reads larger than 128K as "large."
            options.mImmediateDownloadThreshold = 1ul << 17;
            return options;
        }());

    // Kick off a single large read.
    auto result = execute(readOnce, *file, 32_KiB, 128_KiB + 1, StreamReadTag{true});

    // Make sure our read succeeded.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And returned valid data.
    ASSERT_TRUE(compare(*result, mFileContent, 32_KiB, result->size()));

    // Wait for the read's range to finish downloading.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // Make sure the file's ranges match what we've downloaded.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(32_KiB, mFileContent.size())));
}

TEST_F(FileServiceTests, read_large_with_alignment_succeeds)
{
    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our test file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Tweak service options.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Align to a 64K boundary.
            options.mJumpBackwardAlignment = 16;
            options.mJumpBackwardDistance = chrono::milliseconds{0};

            // Consider reads larger than 128K as "large."
            options.mImmediateDownloadThreshold = 1ul << 17;

            return options;
        }());

    // Kick off a single large read.
    auto result = execute(readOnce, *file, 96_KiB, 128_KiB + 1, StreamReadTag{true});

    // Make sure our read succeeded.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And returned valid data.
    ASSERT_TRUE(compare(*result, mFileContent, 96_KiB, result->size()));

    // Make sure any pending range downloads have completed.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have a single range on disk.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(64_KiB, mFileContent.size())));
}

TEST_F(FileServiceTests, read_normal_extends_to_end_of_file_succeeds)
{
    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could open our file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure the service doesn't cancel our downloads.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            return options;
        }());

    // Read a tiny chunk of data in the middle of the file.
    auto result0 = execute(read, *file, 512_KiB, 4_KiB, NormalReadTag{});

    // Make sure the read completed successfully.
    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And returned the data we expected.
    ASSERT_TRUE(compare(*result0, mFileContent, 512_KiB, 4_KiB));

    // Make sure our download has completed.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // The download should've been extended until the end of the file.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(512_KiB, 1_MiB)));

    // Read a tiny chunk of data at the start of the file.
    auto result1 = execute(read, *file, 0, 4_KiB, NormalReadTag{});

    // Make sure the read succeeded and returned valid data.
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result1, mFileContent, 0, 4_KiB));

    // Wait for any new downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // The new download should've been extended as far as possible.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, read_normal_doesnt_fill_downloading_gaps_succeeds)
{
    // Generate some data for a test file.
    const auto content = randomBytes(1_MiB);

    // Create a test file we can safely modify.
    const auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our test file for IO.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Disable automatic flushing.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMinimumFileFlushDelay = std::chrono::seconds::max();
            options.mMaximumFileFlushDelay = std::chrono::seconds::max();
            return options;
        }());

    // Write some data to the file to create some gaps.
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 484_KiB, 16_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 500_KiB, 524_KiB),
              FILE_SUCCESS);

    const auto scopedRecording = scopedPartialDownloadRecord();

    // Don't redownload any data in order to fill gaps.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumGapDistance = 0;
            return options;
        }());

    // Fill the gap between 468K and 484K.
    auto waiter0 = readOnce(*file, 468_KiB, 4_KiB, NormalReadTag{});

    // Make sure our gap's downloading before changing options.
    std::vector<PartialDownloadRecorder::Call> downloading;
    std::vector<PartialDownloadRecorder::Call> expected = {{*handle, 16_KiB, 468_KiB}};

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return (downloading = PartialDownloadRecorder::instance().snapshot()) == expected;
        },
        mDefaultTimeout));

    ASSERT_EQ(downloading, expected);

    // Redownload as much as needed in order to fill gaps.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumGapDistance = 32_KiB;
            return options;
        }());

    // Try and fill all gaps between 452K and 484K.
    auto waiter1 = readOnce(*file, 452_KiB, 32_KiB, NormalReadTag{});

    // Make sure the gaps are filled by distinct downloads.
    expected = {{*handle, 16_KiB, 468_KiB}, {*handle, 16_KiB, 452_KiB}};

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return (downloading = PartialDownloadRecorder::instance().snapshot()) == expected;
        },
        mDefaultTimeout));

    ASSERT_EQ(downloading, expected);

    // Make sure our reads have completed.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure both reads succeeded.
    auto result0 = waiter0.get();
    auto result1 = waiter1.get();

    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure both reads returned valid data.
    EXPECT_EQ(content.compare(468 * 1024, result0->size(), *result0), 0);
    EXPECT_EQ(content.compare(452 * 1024, result1->size(), *result1), 0);
}

TEST_F(FileServiceTests, read_normal_fills_gaps_succeeds)
{
    // Generate some data for a test file.
    const auto content = randomBytes(1_MiB);

    // Create a test file we can safely modify.
    const auto handle = mClient->upload(content, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our test file for IO.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Disable automatic flushing and set max gap distance to 4K.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMinimumFileFlushDelay = std::chrono::seconds::max();
            options.mMaximumFileFlushDelay = std::chrono::seconds::max();
            options.mMaximumGapDistance = 4_KiB;
            return options;
        }());

    // Write some data so that there a few small gaps to fill.
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 992_KiB, 4_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 1000_KiB, 4_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 1008_KiB, 5_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), content.data(), *file, 0, 1017_KiB, 4_KiB),
              FILE_SUCCESS);

    const auto scopedRecording = scopedPartialDownloadRecord();

    // Read a tiny chunk of data just before the first chunk we wrote above.
    auto waiter0 = readOnce(*file, 984_KiB, 4_KiB, NormalReadTag{});

    // Make sure the gaps are filled by a single download.
    std::vector<PartialDownloadRecorder::Call> downloading;
    std::vector<PartialDownloadRecorder::Call> expected = {{*handle, 24_KiB, 984_KiB}};

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return (downloading = PartialDownloadRecorder::instance().snapshot()) == expected;
        },
        mDefaultTimeout));

    ASSERT_EQ(downloading, expected);

    // Make sure our read succeeded and returned valid data.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);

    auto result0 = waiter0.get();
    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result0, content, 984_KiB, result0->size()));

    // Make sure our download has completed.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // Two ranges should be present on disk.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(984_KiB, 1013_KiB), FileRange(1017_KiB, 1021_KiB)));
}

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

TEST_F(FileServiceTests, read_normal_succeeds)
{
    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Read all of the file's data.
    auto result = execute(read, *file, 0, mFileContent.size(), NormalReadTag{});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result, mFileContent, 0, mFileContent.size()));
}

TEST_F(FileServiceTests, read_removed_file_succeeds)
{
    // Create a file for us to play with.
    auto handle = mClient->upload(randomBytes(512_KiB), randomName(), mRootHandle);

    // Make sure we could create our file.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Open the file for reading.
    auto file = mClient->fileOpen(*handle);

    // Make sure we could open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Read some data from the file.
    auto data0 = execute(read, *file, 0, 256_KiB, StreamReadTag{true});

    // Make sure the read succeeded.
    ASSERT_EQ(data0.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Remove the file from the cloud.
    ASSERT_EQ(mClient->remove(*handle), API_OK);

    // Make sure we can read data we've already retrieved.
    auto data1 = execute(read, *file, 0, 256_KiB, StreamReadTag{true});

    ASSERT_EQ(data1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(data0->compare(*data1), 0);

    // Reading new data should fail.
    data1 = execute(read, *file, 256_KiB, 256_KiB, StreamReadTag{true});
    ASSERT_EQ(data1.errorOr(FILE_SUCCESS), FILE_REMOVED);
}

TEST_F(FileServiceTests, read_same_range_concurrently_succeeds)
{
    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Kick off two reads for the entire file.
    auto waiter0 = read(*file, 0, mFileContent.size(), StreamReadTag{true});
    auto waiter1 = read(*file, 0, mFileContent.size(), StreamReadTag{true});

    // Wait for both reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure each read succeeded.
    auto result0 = waiter0.get();
    auto result1 = waiter1.get();

    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure neither read returns corrupt data.
    ASSERT_TRUE(compare(*result0, mFileContent, 0, mFileContent.size()));
    ASSERT_TRUE(compare(*result1, mFileContent, 0, mFileContent.size()));
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
TEST_F(FileServiceTests, read_small_during_large_succeeds)
{
    // Generate data for a large test file.
    auto data = randomBytes(16_MiB);

    // Create a large test file for us to play with.
    auto handle = mClient->upload(data, randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our large file for reading.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Tweak service options.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Reads greater than 4K are large.
            options.mImmediateDownloadThreshold = 4_KiB;

            // Don't perform any range extension.
            options.mMinimumRangeSize = 0;

            return options;
        }());

    const auto scopedRecording = scopedPartialDownloadRecord();

    // Kick off two small reads towards the end of the file.
    auto waiter0 = read(*file, 16_MiB - 12_KiB, 4_KiB, StreamReadTag{true});
    auto waiter1 = read(*file, 16_MiB - 4_KiB, 4_KiB, StreamReadTag{true});

    // Kick off a large read of the entire file.
    auto waiter2 = read(*file, 0, 16_MiB, StreamReadTag{true});

    std::vector<PartialDownloadRecorder::Call> downloading;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return (downloading = PartialDownloadRecorder::instance().snapshot()).size() == 3;
        },
        mDefaultTimeout));

    ASSERT_THAT(downloading,
                UnorderedElementsAreArray(
                    std::vector<PartialDownloadRecorder::Call>{{*handle, 4_KiB, 16_MiB - 12_KiB},
                                                               {*handle, 4_KiB, 16_MiB - 4_KiB},
                                                               {*handle, 16_MiB, 0}}));

    // Wait for our small reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure our small reads completed successfully.
    auto result0 = waiter0.get();
    auto result1 = waiter1.get();

    ASSERT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that they returned the data we expected.
    ASSERT_TRUE(compare(*result0, data, 16_MiB - 12_KiB, 4_KiB));
    ASSERT_TRUE(compare(*result1, data, 16_MiB - 4_KiB, 4_KiB));

    // Make sure each small read's data is now on disk.
    auto computed = toSet(file->ranges());

    static const FileRangeVector expected = {{16_MiB - 12_KiB, 16_MiB - 8_KiB},
                                             {16_MiB - 4_KiB, 16_MiB}}; // expected

    ASSERT_TRUE(contains(expected, computed));

    // Wait for our large read to complete.
    ASSERT_NE(waiter2.wait_for(mDefaultTimeout), timeout);

    // Makes sure our large read succeeded.
    auto result2 = waiter2.get();

    ASSERT_EQ(result2.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that it gave us the data we expected.
    ASSERT_TRUE(compare(*result2, data, 0, data.size()));

    // We should now have a single contiguous range on disk.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 16_MiB)));
}
#endif

TEST_F(FileServiceTests, read_small_size_extension_succeeds)
{
    // Open our test file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Tweak service options.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;

            // Reads greater than 64K are large.
            options.mImmediateDownloadThreshold = 64_KiB;

            // Small reads are extended to 64K in size.
            options.mMinimumRangeSize = 64_KiB;

            return options;
        }());

    // Perform two small reads.
    auto waiter0 = readOnce(*file, 0, 4_KiB, StreamReadTag{true});
    auto waiter1 = readOnce(*file, 68_KiB, 4_KiB, StreamReadTag{true});

    // Wait for both of our reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure our reads completed successfully.
    auto result0 = waiter0.get();
    auto result1 = waiter1.get();

    // And gave us some of the data we expected.
    ASSERT_TRUE(compare(*result0, mFileContent, 0, result0->size()));
    ASSERT_TRUE(compare(*result1, mFileContent, 68_KiB, result1->size()));

    // Wait for any range downloads to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have two 64K blocks on disk.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 64_KiB), FileRange(68_KiB, 132_KiB)));
}

TEST_F(FileServiceTests, read_succeeds)
{
    // Convenience.
    using std::chrono::seconds;

    // Open a file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // No minimum range size.
    // Persist the access time on every read so the assertions below can observe
    // it being bumped (production throttles this via mAccessTimeUpdateInterval).
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            options.mAccessTimeUpdateInterval = std::chrono::seconds(0);
            return options;
        }());

    // Latch the file's access time.
    auto accessed = file->info().accessed();

    // Make sure we can differentiate the read's access time.
    std::this_thread::sleep_for(2s);

    // We should be able to read 64KiB from the beginning of the file.
    auto result = execute(read, *file, 0, 64_KiB, StreamReadTag{true});

    // Make sure the file's access time have been bumped.
    EXPECT_GT(file->info().accessed(), accessed);

    // Make sure the read completed successfully.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that it provided the data we expected.
    EXPECT_TRUE(compare(*result, mFileContent, 0, 64_KiB));

    // Make sure the range is considered to be in storage.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 64_KiB)));

    // Latch the file's access time.
    accessed = file->info().accessed();

    // Make sure we can differentiate the read's access time.
    std::this_thread::sleep_for(2s);

    // Read another 64KiB.
    result = execute(read, *file, 64_KiB, 64_KiB, StreamReadTag{true});

    // Make sure the file's access time have been bumped.
    EXPECT_GT(file->info().accessed(), accessed);

    // Make sure the read completed successfully.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that it provided the data we expected.
    EXPECT_TRUE(compare(*result, mFileContent, 64_KiB, 64_KiB));

    // We should have one 128KiB range in storage.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 128_KiB)));

    // Latch the file's access time.
    accessed = file->info().accessed();

    // Make sure we can differentiate the read's access time.
    std::this_thread::sleep_for(2s);

    // Kick off two reads in parallel.
    auto waiter0 = read(*file, 128_KiB, 64_KiB, StreamReadTag{true});
    auto waiter1 = read(*file, 192_KiB, 64_KiB, StreamReadTag{true});

    // Wait for our reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure the file's access time have been bumped.
    EXPECT_GT(file->info().accessed(), accessed);

    // Make sure both reads succeeded.
    auto result0 = waiter0.get();
    auto result1 = waiter1.get();

    EXPECT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    ASSERT_FALSE(HasFailure());

    // Make sure both reads gave us what we expected.
    EXPECT_TRUE(compare(*result0, mFileContent, 128_KiB, 64_KiB));
    EXPECT_TRUE(compare(*result1, mFileContent, 192_KiB, 64_KiB));

    // We should have one 256KiB range in storage.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 256_KiB)));

    // Make sure we correctly handle like identical reads.
    waiter0 = read(*file, 256_KiB, 64_KiB, StreamReadTag{true});
    waiter1 = read(*file, 256_KiB, 64_KiB, StreamReadTag{true});

    // Wait for both reads to complete.
    ASSERT_NE(waiter0.wait_for(mDefaultTimeout), timeout);
    ASSERT_NE(waiter1.wait_for(mDefaultTimeout), timeout);

    // Make sure both reads succeeded.
    result0 = waiter0.get();
    result1 = waiter1.get();

    EXPECT_EQ(result0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(result1.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure we read what we expected.
    EXPECT_TRUE(compare(*result0, mFileContent, 256_KiB, 64_KiB));
    EXPECT_TRUE(compare(*result1, mFileContent, 256_KiB, 64_KiB));

    // Latch the file's access time.
    accessed = file->info().accessed();

    // Make sure we can differentiate the read's access time.
    std::this_thread::sleep_for(2s);

    // Make sure zero length reads are handled correctly.
    result = execute(read, *file, 0, 0, StreamReadTag{true});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(result->empty());

    // Zero length reads shouldn't change a file's access time.
    EXPECT_EQ(file->info().accessed(), accessed);

    // Make sure reads are clamped.
    result = execute(read, *file, 768_KiB, 512_KiB, StreamReadTag{true});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(compare(*result, mFileContent, 768_KiB, 256_KiB));

    // Make sure the file's access time have been bumped.
    EXPECT_GT(file->info().accessed(), accessed);

    // Reads should never dirty a file.
    ASSERT_FALSE(file->info().dirty());
}

TEST_F(FileServiceTests, read_write_overlap_succeeds)
{
    // Generate some data for us to write to our file.
    auto data = randomBytes(256_KiB);

    // Open our file for writing.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we don't download all of the file's data at once.
    mClient->setDownloadSpeed(262144);

    // Begin a read of the entire file.
    auto result = execute(readOnce, *file, 0, mFileContent.size(), StreamReadTag{true});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Write two 256K ranges within our file.
    ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 256_KiB, 256_KiB),
              FILE_SUCCESS);
    ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 768_KiB, 256_KiB),
              FILE_SUCCESS);

    // Wait for the file to finish downloading.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // We should have one contiguous range.
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));

    // Adjust expected content.
    auto expected = mFileContent;

    expected.replace(256_KiB, 256_KiB, data);
    expected.replace(768_KiB, 256_KiB, data);

    // Make sure the file's content is as we expect.
    auto computed = execute(read, *file, 0, mFileContent.size(), StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_TRUE(compare(*computed, expected, 0, computed->size()));
}

TEST_F(FileServiceTests, read_write_sequence)
{
    // Try and open our test file.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some data for us to write to the file.
    auto expected = randomBytes(512_KiB);

    // Make sure our initial read doesn't complete too quickly.
    mClient->setDownloadSpeed(4096);

    // Initiate a requset to read all of the file's data.
    auto read0 = readOnce(*file, 0, 1_MiB, StreamReadTag{true});

    // Initiate a request to overwrite all of the file's data.
    auto write = testing::write(ApplicationData(), expected.data(), *file, 0, 0, expected.size());

    // Initiate a request to read all of the file's new data.
    auto read1 = read(*file, 0, expected.size(), StreamReadTag{true});

    // Allow our reads to complete quickly.
    mClient->setDownloadSpeed(0);

    // Wait for our requests to complete.
    EXPECT_NE(read0.wait_for(mDefaultTimeout), timeout);
    EXPECT_NE(write.wait_for(mDefaultTimeout), timeout);
    EXPECT_NE(read1.wait_for(mDefaultTimeout), timeout);

    // One or more requests timed out.
    if (HasFailure())
        return;

    // Make sure all of our requests succeeded.
    auto readResult0 = read0.get();
    auto readResult1 = read1.get();
    auto writeResult = write.get();

    EXPECT_EQ(readResult0.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(readResult1.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_EQ(writeResult, FILE_SUCCESS);

    // One or more requests failed.
    if (HasFailure())
        return;

    // Both reads should return the file's original data.
    EXPECT_TRUE(compare(*readResult0, mFileContent, 0, readResult0->size()));
    EXPECT_TRUE(compare(*readResult1, mFileContent, 0, readResult1->size()));

    // Initiate a read for the data we wrote.
    auto readResult2 = execute(read, *file, 0, expected.size(), StreamReadTag{true});

    // Make sure the read succeeded.
    ASSERT_EQ(readResult2.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that it returned the data we wrote.
    EXPECT_TRUE(compare(*readResult2, expected, 0, expected.size()));
}

TEST_F(FileServiceTests, reclaim_all_batched_succeeds)
{
    // Handles of our test files.
    std::vector<NodeHandle> handles;

    // Create some test files for us to play with.
    for (auto i = 0; i < 4; ++i)
    {
        // Generate some data for our file.
        auto data = randomBytes(1_MiB);

        // Generate a name for our file.
        auto name = randomName();

        // Try and upload our test file.
        auto handle = mClient->upload(data, name, mRootHandle);

        // Make sure the upload succeeded.
        ASSERT_EQ(handle.errorOr(API_OK), API_OK);

        // Remember the file's node handle.
        handles.emplace_back(*handle);
    }

    // Tracks each file that we've opened.
    std::vector<File> files;

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mImmediateDownloadThreshold = 512_KiB;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    std::uint64_t totalAllocated = 0;

    // Open and read each file.
    for (auto handle: handles)
    {
        // Try and open the file.
        auto file = mClient->fileOpen(handle);

        // Make sure we could open the file.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Read some data from the file.
        auto data = execute(read, *file, 0, 512_KiB, StreamReadTag{true});

        // Make sure the read succeeded.
        ASSERT_EQ(data.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Update our running total.
        totalAllocated += file->info().allocatedSize();

        // Make sure the service doesn't purge the file.
        files.emplace_back(std::move(*file));
    }

    // So we'll reclaim all files currently in storage.
    mClient->fileService().reclaimOptions(
        []()
        {
            auto options = DefaultReclaimOptions;
            options.mAgeThreshold = std::chrono::minutes(0);
            options.mBatchSize = SIZE_MAX;
            options.mReclaimThreshold = 0;
            return options;
        }());

    // Determine how much storage the service is using.
    auto sizeBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we're using only as much as we read.
    ASSERT_EQ(totalAllocated, sizeBefore->mAllocatedSize);

    // Make sure we'll actually reclaim something.
    EXPECT_GT(sizeBefore->mReclaimableSize, 0u);

    // Try and reclaim all files in storage.
    auto reclaimed = execute(reclaimAll, mClient);
    EXPECT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    EXPECT_EQ(reclaimed.valueOr(0ul), sizeBefore->mReclaimableSize);

    // Make sure storage was reclaimed.
    auto sizeAfter = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    EXPECT_EQ(sizeAfter->mReportedSize, 0ul);
}

TEST_F(FileServiceTests, reclaim_all_succeeds)
{
    // Handles of our test files.
    std::vector<NodeHandle> handles;

    // Create some test files for us to play with.
    for (auto i = 0; i < 4; ++i)
    {
        // Generate some data for our file.
        auto data = randomBytes(1_MiB);

        // Generate a name for our file.
        auto name = randomName();

        // Try and upload our test file.
        auto handle = mClient->upload(data, name, mRootHandle);

        // Make sure the upload succeeded.
        ASSERT_EQ(handle.errorOr(API_OK), API_OK);

        // Remember the file's node handle.
        handles.emplace_back(*handle);
    }

    // Tracks each file that we've opened.
    std::vector<File> files;

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Tracks total space allocated for our files.
    std::uint64_t totalAllocated = 0;
    std::uint64_t totalReported = 0;
    std::uint64_t totalSize = 0;

    // Open, read and modify each file.
    for (auto handle: handles)
    {
        // Try and open the file.
        auto file = mClient->fileOpen(handle);

        // Make sure we could open the file.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Read some data from the file.
        auto data = execute(read, *file, 0, 512_KiB, StreamReadTag{true});

        // Make sure the read succeeded.
        ASSERT_EQ(data.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Modify the file.
        ASSERT_EQ(execute(write, ApplicationData(), data->data(), *file, 0, 0, 32_KiB),
                  FILE_SUCCESS);

        // How much space has this file been allocated?
        auto allocated = file->info().allocatedSize();
        auto reported = file->info().reportedSize();
        auto nodeSize = file->info().size();

        // Factor this file's into our total.
        totalAllocated += allocated;
        totalReported += reported;
        totalSize += nodeSize;

        // Make sure the service doesn't purge the file.
        files.emplace_back(std::move(*file));
    }

    // Determine how much storage the service is using.
    auto sizeBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we're using only as much as we read.
    ASSERT_EQ(totalAllocated, sizeBefore->mAllocatedSize);

    // Try and reclaim some storage.
    //
    // This should have no effect as we've specified no quota.
    auto reclaimed = execute(reclaimAll, mClient);
    ASSERT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(reclaimed.valueOr(0ul), 0ul);

    // Make sure no storage was reclaimed.
    auto sizeAfter = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(sizeAfter->mAllocatedSize, sizeBefore->mAllocatedSize);

    ReclaimOptions reclaimOptions{};
    // Let the service know it should store no more than 512K and triggered above 544K.
    reclaimOptions.mReclaimThreshold = 544_KiB;
    reclaimOptions.mReclaimTarget = 512_KiB;

    // Reclaim files that haven't been accessed for three hours.
    reclaimOptions.mAgeThreshold = std::chrono::hours(3);

    mClient->fileService().reclaimOptions(reclaimOptions);

    // Nothing can be reclaimed as we accessed recently
    sizeBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(0, sizeBefore->mReclaimableSize);
    ASSERT_EQ(totalAllocated, sizeBefore->mAllocatedSize);
    ASSERT_EQ(totalReported, sizeBefore->mReportedSize);
    ASSERT_EQ(totalSize, sizeBefore->mTotalSize);

    // Try and reclaim storage.
    //
    // This should also have no effect as we accessed the files recently.
    reclaimed = execute(reclaimAll, mClient);
    ASSERT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(reclaimed.valueOr(0ul), 0ul);

    // Make sure no storage was reclaimed.
    sizeAfter = mClient->fileService().storageInfo();

    ASSERT_EQ(sizeAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(sizeBefore->mAllocatedSize, sizeAfter->mAllocatedSize);

    // Let the service know it can reclaim files regardless of access time.
    reclaimOptions.mAgeThreshold = std::chrono::hours(0);

    // Reclaim a single file at a time.
    reclaimOptions.mBatchSize = 1;

    mClient->fileService().reclaimOptions(reclaimOptions);

    // One file cannot be reclaimed
    sizeBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_LE(totalAllocated - sizeBefore->mReclaimableSize, reclaimOptions.mReclaimTarget);
    ASSERT_EQ(totalAllocated, sizeBefore->mAllocatedSize);
    ASSERT_EQ(totalReported, sizeBefore->mReportedSize);
    ASSERT_EQ(totalSize, sizeBefore->mTotalSize);

    // Try and reclaim storage.
    reclaimed = execute(reclaimAll, mClient);
    ASSERT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(*reclaimed, sizeBefore->mReclaimableSize);

    // Make sure storage was reclaimed.
    sizeAfter = mClient->fileService().storageInfo();
    ASSERT_EQ(sizeAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(0, sizeAfter->mReclaimableSize);
    ASSERT_EQ(totalAllocated - sizeBefore->mReclaimableSize, sizeAfter->mAllocatedSize);
    ASSERT_GT(sizeBefore->mReportedSize, sizeAfter->mReportedSize);
    ASSERT_EQ(totalSize, sizeAfter->mTotalSize);

    // For later comparison.
    sizeBefore = sizeAfter;

    // Try and reclaim storage again.
    //
    // This should have no effect as we're already below the quota.
    reclaimed = execute(reclaimAll, mClient);
    ASSERT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(reclaimed.valueOr(0ul), 0ul);

    // Make sure no more storage was reclaimed.
    sizeAfter = mClient->fileService().storageInfo();

    ASSERT_EQ(sizeAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(*sizeAfter, *sizeBefore);
}

TEST_F(FileServiceTests, reclaim_cancel_on_file_destruction_succeeds)
{
    // Open the test file.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch the file's content.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Reclaim the file's storage.
    auto waiter = reclaim(std::move(*file));

    // Wait for the reclamation to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Reopen the file.
    file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Fetch the file's content (if necessary.)
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Mark the file as modified (to force a flush.)
    ASSERT_EQ(execute(touch, ApplicationData(), *file, 0), FILE_SUCCESS);

    // Reclaim the file's storage.
    waiter = reclaim(std::move(*file));

    // Wait for reclamation to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
}

TEST_F(FileServiceTests, reclaim_concurrent_succeeds)
{
    // Disable readahead and reclamation.
    mClient->fileService().serviceOptions(DefaultOptions);
    mClient->fileService().reclaimOptions(DisableReclaim);

    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure all of the file's content is present on disk.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Make sure the file's actually taking space on disk.
    auto usedBefore = mClient->fileService().storageUsed();
    ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_GE(*usedBefore, mFileContent.size());

    // Initiate several concurrent reclaim requests.
    using ReclaimResult = decltype(reclaim(std::declval<File>()));
    using ReclaimResultVector = std::vector<ReclaimResult>;

    ReclaimResultVector reclamations;

    for (auto i = 0; i < 8; ++i)
        reclamations.emplace_back(reclaim(*file));

    // Wait for all reclamations to complete.
    while (!reclamations.empty())
    {
        ASSERT_NE(reclamations.back().wait_for(mDefaultTimeout), timeout);
        ASSERT_EQ(reclamations.back().get().errorOr(FILE_SUCCESS), FILE_SUCCESS);
        reclamations.pop_back();
    }

    // Make sure disk space has actually been reclaimed.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return mClient->fileService().storageUsed().valueOr(UINT64_MAX) == 0;
        },
        mDefaultTimeout));

    auto usedAfter = mClient->fileService().storageUsed();
    ASSERT_EQ(usedAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_LT(*usedAfter, *usedBefore);
    ASSERT_EQ(*usedAfter, 0ul);
}

TEST_F(FileServiceTests, reclaim_foreign_file_succeeds)
{
    // Create a foreign client.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log in the client.
    ASSERT_EQ(client->login(1), API_OK);

    // Get a link to mClient's test file.
    auto link = mClient->getPublicLink(mFileHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Add mClient's test file to our foreign client.
    auto id = client->fileAdd(*link);
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Open the test file.
    auto file = client->fileOpen(*id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Retrieve the file's data.
    ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);

    // Figure out how much space our file is using on disk.
    auto allocated = file->info().allocatedSize();

    // Make sure the file's footprint is what we expect it is.
    ASSERT_GE(allocated, mFileContent.size());

    // Reclaim the file's storage.
    auto reclaimed = execute(reclaim, *file);
    ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(allocated, *reclaimed);

    // Make sure the file's storage footprint has decreased.
    EXPECT_EQ(file->info().allocatedSize(), 0u);
}

TEST_F(FileServiceTests, reclaim_after_delay_and_period_succeeds)
{
    // Convenience.
    using std::chrono::hours;
    using std::chrono::minutes;
    using std::chrono::seconds;

    // Keeps track of our test files.
    std::vector<File> files;

    // Disable reclamation.
    mClient->fileService().serviceOptions(DefaultOptions);
    auto reclaimOptions = DisableReclaim;
    mClient->fileService().reclaimOptions(reclaimOptions);

    // Create a few files for us to test with.
    for (size_t i = 0; i < 4; ++i)
    {
        // Generate some data for our test file.
        auto data = randomBytes(1_MiB);

        // Generate a name for our test file.
        auto name = randomName();

        // Try and upload our test file to the cloud.
        auto handle = mClient->upload(data, name, mRootHandle);

        // Make sure the upload succeeded.
        ASSERT_EQ(handle.errorOr(API_OK), API_OK);

        // Try and open our test file.
        auto file = mClient->fileOpen(*handle);

        // Make sure we could open our file.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Read some data from the file.
        auto result = execute(read, *file, 0, 512_KiB, StreamReadTag{true});
        ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Make sure the service doesn't prematurely purge our file.
        files.emplace_back(std::move(*file));
    }

    // Make sure our storage footprint is as we expect.
    auto usedBefore = mClient->fileService().storageUsed();
    ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_GE(*usedBefore, 512_KiB * files.size());

    // Enable storage reclamation with a delay and a period.
    reclaimOptions.mAgeThreshold = hours(0);
    reclaimOptions.mDelay = seconds(10);
    reclaimOptions.mPeriod = seconds(10);
    reclaimOptions.mReclaimThreshold = 512_KiB;
    reclaimOptions.mReclaimTarget = 512_KiB;

    mClient->fileService().reclaimOptions(reclaimOptions);

    // Wait for storage to be reclaimed (delay-based).
    EXPECT_TRUE(waitFor(
        [&]()
        {
            // How much space have we used?
            auto used = mClient->fileService().storageUsed();

            // Have we fallen below the reclamation threshold?
            return used && *used <= reclaimOptions.mReclaimTarget;
        },
        minutes(5)));

    auto usedAfterDelay = mClient->fileService().storageUsed();
    ASSERT_EQ(usedAfterDelay.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    EXPECT_LT(*usedAfterDelay, *usedBefore);
    EXPECT_GE(reclaimOptions.mReclaimTarget, *usedAfterDelay);

    // Read again to use the storage
    for (auto& file: files)
    {
        // Read some data from the file.
        auto result = execute(read, file, 0, 512_KiB, StreamReadTag{true});
        ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    }

    // Don't get storage as the reclamation is running, the storage information is unstable
    // Wait for storage to be reclaimed again (period-based).
    EXPECT_TRUE(waitFor(
        [&]()
        {
            // How much space have we used?
            auto used = mClient->fileService().storageUsed();

            // Have we fallen below the reclamation threshold?
            return used && *used <= reclaimOptions.mReclaimTarget;
        },
        minutes(5)));

    auto usedAfterPeriod = mClient->fileService().storageUsed();
    ASSERT_EQ(usedAfterPeriod.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    // Compared with usedBefore as we couldn't get a stable storage usage once reclamation starts
    EXPECT_LT(*usedAfterPeriod, *usedBefore);
    EXPECT_GE(reclaimOptions.mReclaimTarget, *usedAfterPeriod);
}

TEST_F(FileServiceTests, reclaim_modified_succeeds)
{
    // Generate data for us to write to the cloud.
    auto expected = randomBytes(512_KiB);

    // Create a file that we can modify.
    const auto name = randomName();
    auto handle = mClient->upload(expected, name, mRootHandle);

    // Make sure we could create our test file.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Find out how much space the service is currently using.
    auto usedBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(usedBefore->mAllocatedSize, 0);

    // Read and write file in the scope (so file object is not alive outside)
    {
        // Open the file for IO.
        auto file = mClient->fileOpen(*handle);

        // Make sure we could open our file.
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Read some data from the file.
        auto computed = execute(read, *file, 0, 64_KiB, StreamReadTag{true});
        ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Write some data to the file.
        ASSERT_EQ(execute(write, ApplicationData(), expected.data(), *file, 0, 256_KiB, 64_KiB),
                  FILE_SUCCESS);
        ASSERT_TRUE(file->info().dirty());

        // Update our expected buffer.
        expected.replace(256_KiB, 64_KiB, expected, 0, 64_KiB);
    }

    // Find out how much space the service is currently using.
    usedBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_GE(usedBefore->mAllocatedSize, 64_KiB + 64_KiB);

    // Try and reclaim storage.
    // So we'll reclaim all files currently in storage immediately
    mClient->fileService().reclaimOptions(
        []()
        {
            auto options = DefaultReclaimOptions;
            options.mAgeThreshold = std::chrono::minutes(0);
            options.mBatchSize = SIZE_MAX;
            options.mReclaimTarget = 0;
            options.mReclaimThreshold = 0;
            return options;
        }());

    auto reclaimed = execute(reclaimAll, mClient);

    // Make sure reclamation succeeded.
    ASSERT_EQ(reclaimed.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_EQ(*reclaimed, usedBefore->mAllocatedSize);

    // Make sure a new copy of our file has been uploaded to the cloud.
    ErrorOr<NodeHandle> newHandle;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            newHandle = mClient->handle(mRootHandle, name);
            return newHandle && newHandle != *handle;
        },
        mDefaultTimeout));

    ASSERT_EQ(newHandle.errorOr(API_OK), API_OK);
    ASSERT_NE(newHandle, *handle);
}

// Reclaiming a file's storage empties its cache file but must not change the
// file's size: once the file's reopened, say after the application restarts,
// its content must still be readable from the cloud.
TEST_F(FileServiceTests, reclaim_reopen_read_succeeds)
{
    // Generate a name for our client.
    const auto name = "file_service_" + randomName();

    // Create a client we can safely logout.
    auto client = CreateClient(name);
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Create a file for us to open.
    const auto content = randomBytes(512_KiB);
    const auto handle = client->upload(content, randomName(), "/z");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Make sure the service's options are in a known state.
    client->fileService().serviceOptions(DefaultOptions);

    // Convenience.
    const auto id = FileID::from(*handle);

    // Cache the file's content and then reclaim its storage.
    {
        // Open our test file for reading.
        auto file = client->fileOpen(id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Retrieve the file's content.
        ASSERT_EQ(execute(fetch, *file), FILE_SUCCESS);
        ASSERT_GE(file->info().allocatedSize(), content.size());

        // Reclaim the file's storage.
        auto reclaimed = execute(reclaim, *file);
        ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // The file's cache file is now empty but the file itself is unchanged.
        ASSERT_EQ(file->info().allocatedSize(), 0u);
        ASSERT_EQ(file->info().size(), content.size());
        ASSERT_TRUE(file->ranges().empty());
    }

    // Retrieve the client's session token.
    const auto session = client->sessionToken();
    ASSERT_EQ(session.errorOr(API_OK), API_OK);

    // Log the client out, taking care to keep our session alive.
    ASSERT_EQ(client->logout(true), API_OK);

    // Log the client back in.
    ASSERT_EQ(client->login(*session), API_OK);

    // Reopen the test file: its cache file is empty but the file itself
    // mustn't be mistaken for an empty file.
    auto file = client->fileOpen(id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    ASSERT_EQ(file->info().size(), content.size());
    ASSERT_FALSE(file->info().dirty());
    ASSERT_TRUE(file->ranges().empty());

    // A streaming read at the start of the file must deliver data rather
    // than report that there's nothing left to read.
    auto computed = execute(read, *file, 0, 2, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*computed, content, 0, 2));

    // As must a read of the entire file.
    computed = execute(read, *file, 0, content.size(), StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*computed, content, 0, content.size()));
}

TEST_F(FileServiceTests, reclaim_single_succeeds)
{
    // Generate data for us to write to the cloud.
    auto expected = randomBytes(512_KiB);

    // Create a file that we can modify.
    auto handle = mClient->upload(expected, randomName(), mRootHandle);

    // Make sure we could create our test file.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file for IO.
    auto file = mClient->fileOpen(*handle);

    // Make sure we could open our file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Read some data from the file.
    auto computed = execute(read, *file, 0, 64_KiB, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    computed = execute(read, *file, 128_KiB, 64_KiB, StreamReadTag{true});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Write some data to the file.
    ASSERT_EQ(execute(write, ApplicationData(), expected.data(), *file, 0, 256_KiB, 64_KiB),
              FILE_SUCCESS);
    ASSERT_TRUE(file->info().dirty());

    // Update our expected buffer.
    expected.replace(256_KiB, 64_KiB, expected, 0, 64_KiB);

    // Find out how much space the service is currently using.
    auto usedBefore = mClient->fileService().storageInfo();
    ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    ASSERT_GE(usedBefore->mAllocatedSize, 64_KiB + 64_KiB + 64_KiB);

    // So we'll reclaim all files currently in storage.
    mClient->fileService().reclaimOptions(
        []()
        {
            auto options = DefaultReclaimOptions;
            options.mAgeThreshold = std::chrono::minutes(0);
            options.mBatchSize = SIZE_MAX;
            options.mReclaimThreshold = 0;
            options.mReclaimTarget = 0;
            return options;
        }());

    // Try and reclaim the file's storage.
    {
        // For later comparison.
        auto allocatedBefore = file->info().allocatedSize();
        ASSERT_GE(allocatedBefore, 64_KiB + 64_KiB + 64_KiB);

        // Try and reclaim storage.
        auto reclaimed = execute(reclaim, *file);

        // Make sure reclamation succeeded.
        ASSERT_EQ(reclaimed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

        // Convenience.
        auto allocatedAfter = file->info().allocatedSize();

        // Make sure we actually reclaimed space.
        ASSERT_EQ(allocatedAfter, 0);
        ASSERT_EQ(*reclaimed, allocatedBefore - allocatedAfter);

        // Make sure our file's attributes were updated correctly.
        ASSERT_EQ(file->info().reportedSize(), 0u);
        ASSERT_EQ(file->info().size(), expected.size());
    }

    // Make sure a new copy of our file has been uploaded to the cloud.
    auto info = mClient->get(file->info().handle());
    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_NE(*handle, info->mHandle);

    // Make sure we actually reclaimed space.
    auto usedAfter = mClient->fileService().storageUsed();
    ASSERT_EQ(usedAfter.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we can read all of the file's data.
    computed = execute(read, *file, 0, 512_KiB, StreamReadTag{true});

    // Make sure the read completed.
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // And that the data we read was correct.
    ASSERT_TRUE(*computed == expected);
}

TEST_F(FileServiceTests, release_file_within_append_callback_succeeds)
{
    // Create a file we can modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and append some data to the end of the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // The data we want to append to the file.
        auto data = randomBytes(16);

        // So we can wait for the append to complete.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and append to the file.
        file.append(
            ApplicationData(),
            data.data(),
            [file, notifier](auto result)
            {
                notifier->set_value(result.errorOr(FILE_SUCCESS));
            },
            0,
            data.size());

        // Return waiter to our caller.
        return notifier->get_future();
    }();

    // Wait for the append to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the append completed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_within_event_callback_succeeds)
{
    // Create a file we can safely remove.
    auto handle = mClient->upload(randomBytes(256), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and remove the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // So we know when the file's been removed.
        auto notifier = makeSharedPromise<void>();

        // Add an observer.
        mClient->fileService().addObserver(
            [file, notifier](auto)
            {
                // Let waiters know we received an event.
                notifier->set_value();

                // Make sure this observer is removed.
                return FILE_EVENT_OBSERVER_REMOVE;
            });

        // Try and remove the file.
        file.remove([](auto) {}, false);

        // Return the waiter to our caller.
        return notifier->get_future();
    }();

    // Wait for an event to be generated.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
}

TEST_F(FileServiceTests, release_file_within_fetch_callback_succeeds)
{
    // Open a file for us to fetch.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and fetch the file's data.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // So we can wait for the fetch to complete.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and fetch the file's data.
        file.fetch(
            [file, notifier](auto result)
            {
                notifier->set_value(result);
            },
            0);

        // Return waiter to our caller.
        return notifier->get_future();
    }(); // waiter

    // Wait for the fetch to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the fetch completed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_fetch_barrier_callback_succeeds)
{
    // Open a file for us to fetch.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Initiate a fetch for all of the file's data.
    file->fetch([](auto) {}, 0);

    // Signal when the fetch completes.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto notifier = makeSharedPromise<void>();

        file.fetchBarrier(
            [file, notifier]()
            {
                notifier->set_value();
            });

        return notifier->get_future();
    }();

    // Wait for the fetch to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);
}

TEST_F(FileServiceTests, release_file_within_flush_callback_succeeds)
{
    // Open a file for us to fetch.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id()](auto id) -> std::optional<FileLocation>
        {
            static const auto name = randomName();

            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Try and flush the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // So we can wait for the fetch to complete.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and fetch the file's data.
        file.flush(
            [file, notifier](auto result)
            {
                notifier->set_value(result);
            },
            true);

        // Return waiter to our caller.
        return notifier->get_future();
    }(); // waiter

    // Wait for the flush to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the fetch completed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_purge_callback_succeeds)
{
    // Create a file we can purge.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and purge the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto notifier = makeSharedPromise<FileResult>();

        file.remove(
            [file, notifier](auto result)
            {
                notifier->set_value(result);
            },
            true);

        return notifier->get_future();
    }();

    // Wait for the purge to complete.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure purge completed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_reclaim_callback_succeeds)
{
    // Open a file for us to reclaim.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and reclaim the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        // So we can wait for the reclamation to complete.
        auto notifier = makeSharedPromise<FileResult>();

        // Try and reclaim the file.
        file.reclaim(
            [file, notifier](auto result)
            {
                notifier->set_value(result.errorOr(FILE_SUCCESS));
            });

        // Return waiter to our caller.
        return notifier->get_future();
    }(); // waiter

    // Wait for the file to be reclaimed.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure reclamation completed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_remove_callback_succeeds)
{
    // Create a cloud file that we can safely remove.
    auto handle = mClient->upload(randomBytes(256), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open the file.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and remove the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto notifier = makeSharedPromise<FileResult>();

        file.remove(
            [file, notifier](auto result)
            {
                notifier->set_value(result);
            },
            false);

        return notifier->get_future();
    }();

    // Wait for the file to be removed.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the file was removed successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_touch_callback_succeeds)
{
    // Create a file we can safely modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and alter the file's modification time.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto notifier = makeSharedPromise<FileResult>();

        file.touch(
            ApplicationData(),
            [file, notifier](auto result)
            {
                notifier->set_value(result);
            },
            0,
            0);

        return notifier->get_future();
    }();

    // Wait for the file's modification time to be updated.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the file's modification time was updated successfully.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_truncate_callback_succeeds)
{
    // Create a file we can safely modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and truncate the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto notifier = makeSharedPromise<FileResult>();

        file.truncate(
            ApplicationData(),
            [file, notifier](auto result)
            {
                notifier->set_value(result.errorOr(FILE_SUCCESS));
            },
            0,
            0);

        return notifier->get_future();
    }();

    // Wait for the file to be truncated.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure we could truncate the file.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, release_file_within_write_callback_succeeds)
{
    // Create a file we can safely modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and write the file.
    auto waiter = [file = std::move(*file)]() mutable
    {
        auto data = randomBytes(32);
        auto notifier = makeSharedPromise<FileResult>();

        file.write(
            {},
            data.data(),
            [file, notifier](auto result)
            {
                notifier->set_value(result.errorOr(FILE_SUCCESS));
            },
            0,
            0,
            data.size());

        return notifier->get_future();
    }();

    // Wait for the file to be truncated.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure we could truncate the file.
    ASSERT_EQ(waiter.get(), FILE_SUCCESS);
}

TEST_F(FileServiceTests, remove_foreign_file_fails)
{
    // Get a public link for our test directory.
    auto link = mClient->getPublicLink(mRootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Create a client responsible for accessing our test directory.
    auto client = CreateClient("file_service_" + randomName());
    ASSERT_TRUE(client);

    // Log the client into our test directory.
    ASSERT_EQ(client->login(*link), API_OK);

    // Retrieve our file's key data.
    auto keyData = client->keyData(mFileHandle, true);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Log out of the test directory.
    ASSERT_EQ(client->logout(false), API_OK);

    // Log client into a account distinct from mClient.
    ASSERT_EQ(client->login(1), API_OK);

    // Try and add the file to the client.
    auto id = client->fileService().add(mFileHandle, *keyData, mFileContent.size());
    ASSERT_EQ(id.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Try and open the file.
    auto file = client->fileOpen(*id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // You shouldn't be able to remove an external file from the cloud.
    ASSERT_EQ(execute(remove, *file, false), FILE_READONLY);

    // But you should be able to purge it from the service.
    ASSERT_EQ(execute(remove, *file, true), FILE_SUCCESS);
}

TEST_F(FileServiceTests, remove_local_succeeds)
{
    // Records the ID of the file created directly below.
    FileID id;

    // Records how much storage space our test file occupied.
    FileServiceResultOr<std::uint64_t> usedBefore;

    // Don't automatically flush the file to the cloud.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;
            options.mMaximumFileFlushDelay = std::chrono::seconds::max();
            options.mMinimumFileFlushDelay = std::chrono::seconds::max();
            return options;
        }());

    // Create and then remove a local file.
    {
        // Create a local file.
        auto file0 = mClient->fileCreate();

        // Make sure we could create the file.
        ASSERT_EQ(file0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // So we can receive file events.
        auto serviceObserver = observe(mClient->fileService());

        // Latch the file's ID.
        id = file0->info().id();

        // Generate some data to write to our file.
        auto data = randomBytes(512_KiB);

        // Convenience.
        ApplicationData appData{3, applicationID};

        // Write some data to the file.
        expect(FileWriteEvent{appData, FileRange{0, data.size()}, id}, serviceObserver);

        ASSERT_EQ(execute(write, appData, data.data(), *file0, 0, 0, data.size()), FILE_SUCCESS);

        // Figure out how much space our file's using.
        usedBefore = mClient->fileService().storageUsed();

        // Make sure we could determine how much space our file was using.
        ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Remove the file.
        expect(FileRemoveEvent{NodeHandle(), id}, serviceObserver);

        ASSERT_EQ(execute(remove, *file0, false), FILE_SUCCESS);

        // Make sure the file's been marked as removed.
        ASSERT_TRUE(file0->info().removed());

        // Make sure we received a remove event.
        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

        // Make sure we can't get a new reference to a removed file.
        ASSERT_EQ(mClient->fileInfo(id).errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_UNKNOWN_FILE);

        ASSERT_EQ(mClient->fileOpen(id).errorOr(FILE_SERVICE_SUCCESS),
                  FILE_SERVICE_FILE_DOESNT_EXIST);
    }

    // Make sure the file's been removed.
    auto file = mClient->fileOpen(id);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_FILE_DOESNT_EXIST);

    // Make sure storage space has been recovered. The file's storage is only
    // released when its last reference is dropped, which may happen on a
    // worker thread shortly after we release ours.
    auto usedAfter = mClient->fileService().storageUsed();

    ASSERT_TRUE(waitFor(
        [&]()
        {
            usedAfter = mClient->fileService().storageUsed();
            return usedAfter && *usedAfter < *usedBefore;
        },
        mDefaultTimeout))
        << (usedAfter ? "storage used " + std::to_string(*usedAfter) + " not below " +
                            std::to_string(*usedBefore) :
                        std::string("storageUsed() failed: ") + toString(usedAfter.error()));
}

TEST_F(FileServiceTests, remove_cloud_succeeds)
{
    // Generate a name for our file.
    auto name = randomName();

    // Upload a file to the cloud.
    auto handle = mClient->upload(randomBytes(512_KiB), name, mRootHandle);

    // Make sure our file was uploaded.
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // How much storage space our file used before it was removed.
    FileServiceResultOr<std::uint64_t> usedBefore;

    // Open the file, read some data and then remove it.
    {
        // Try and open our file.
        auto file0 = mClient->fileOpen(*handle);

        // Make sure we could open the file.
        ASSERT_EQ(file0.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Latch the file's ID.
        auto id = file0->info().id();

        // Read all data from the file.
        ASSERT_EQ(execute(fetch, *file0), FILE_SUCCESS);

        // Figure out how much storage space our file's using.
        usedBefore = mClient->fileService().storageUsed();
        ASSERT_EQ(usedBefore.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // So we can receive file events.
        auto serviceObserver = observe(mClient->fileService());

        // Remove the file.
        expect(FileRemoveEvent{*handle, id}, serviceObserver);

        ASSERT_EQ(execute(remove, *file0, false), FILE_SUCCESS);

        // Make sure the file's been removed.
        ASSERT_TRUE(waitFor(
            [&]()
            {
                return mClient->get(*handle).errorOr(API_OK) == API_ENOENT &&
                       file0->info().removed();
            },
            mDefaultTimeout));

        // Make sure we received a remove event.
        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

        EXPECT_EQ(mClient->get(*handle).errorOr(API_OK), API_ENOENT);
        EXPECT_TRUE(file0->info().removed());

        // Make sure we can't get a new reference to a removed file.
        ASSERT_EQ(mClient->fileInfo(id).errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_UNKNOWN_FILE);

        ASSERT_EQ(mClient->fileOpen(id).errorOr(FILE_SERVICE_SUCCESS),
                  FILE_SERVICE_FILE_DOESNT_EXIST);
    }

    // Make sure the file's been removed.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_FILE_DOESNT_EXIST);

    // Make sure storage space has been recovered. The file's storage is only
    // released when its last reference is dropped, which may happen on a
    // worker thread shortly after we release ours.
    auto usedAfter = mClient->fileService().storageUsed();

    ASSERT_TRUE(waitFor(
        [&]()
        {
            usedAfter = mClient->fileService().storageUsed();
            return usedAfter && *usedAfter < *usedBefore;
        },
        mDefaultTimeout))
        << (usedAfter ? "storage used " + std::to_string(*usedAfter) + " not below " +
                            std::to_string(*usedBefore) :
                        std::string("storageUsed() failed: ") + toString(usedAfter.error()));
}

TEST_F(FileServiceTests, stream_filedescriptor_succeeds)
{
    // Open a file for streaming.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);
    const auto fd = file->dupFileDescriptor();

    // Make sure we don't stream all of the data at once.
    mClient->setDownloadSpeed(262144);

    // Try and stream the file's data.
    auto waiter = [&]()
    {
        // Where we'll store the data we've streamed.
        auto buffer = std::make_shared<std::string>();
        buffer->resize(mFileContent.size());

        // So we can signal when the file's data has been streamed.
        auto notifier = makeSharedPromise<FileResultOr<std::string>>();

        // Try and stream all of the file's data.
        auto callback = [=, fd = fd.get()](auto result)
        {
            // For a stronger test, process result on the client's thread.
            mClient->execute(
                [=](auto& task)
                {
                    // Client's being torn down.
                    if (task.cancelled())
                        return notifier->set_value(unexpected(FILE_CANCELLED));

                    // Couldn't stream file data.
                    if (!result)
                        return notifier->set_value(unexpected(result.error()));

                    // All data has been streamed.
                    if (!result->mLength)
                        return notifier->set_value(std::move(*buffer));

                    // Add the streamed data to our buffer.
                    assert(result->mOffset + result->mLength <= buffer->size());
                    const auto bytesRead = ::mega::sysread(fd,
                                                           buffer->data() + result->mOffset,
                                                           result->mLength,
                                                           static_cast<off_t>(result->mOffset),
                                                           nullptr,
                                                           nullptr);

                    // Couldn't read from the file descriptor.
                    if (bytesRead < 0)
                        return notifier->set_value(unexpected(FILE_FAILED));

                    // Stream the rest of the file's data.
                    result->mContinue(static_cast<uint64_t>(bytesRead));
                });
        };

        stream(FileStreamFDCallback{std::move(callback)}, std::move(*file), 0, mFileContent.size());

        // Return a waiter to our caller.
        return notifier->get_future();
    }();

    // Wait for the file's data to be streamed.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the file was streamed successfully.
    auto computed = waiter.get();

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure the file's data wasn't corrupted.
    ASSERT_TRUE(compare(*computed, mFileContent, 0, mFileContent.size()));
}

TEST_F(FileServiceTests, stream_succeeds)
{
    // Open a file for streaming.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Make sure we don't stream all of the data at once.
    mClient->setDownloadSpeed(262144);

    // Try and stream the file's data.
    auto waiter = [&]()
    {
        // Where we'll store the data we've streamed.
        auto buffer = std::make_shared<std::string>();

        // So we can signal when the file's data has been streamed.
        auto notifier = makeSharedPromise<FileResultOr<std::string>>();

        // Try and stream all of the file's data.
        auto callback = [=](auto result)
        {
            // For a stronger test, process result on the client's thread.
            mClient->execute(
                [=](auto& task)
                {
                    // Client's being torn down.
                    if (task.cancelled())
                        return notifier->set_value(unexpected(FILE_CANCELLED));

                    // Couldn't stream file data.
                    if (!result)
                        return notifier->set_value(unexpected(result.error()));

                    // All data has been streamed.
                    if (!result->mLength)
                        return notifier->set_value(std::move(*buffer));

                    // Only read 8K at a time to test stream's buffering logic.
                    auto consumed = std::min(8_KiB, result->mLength);

                    // Add the streamed data to our buffer.
                    buffer->append(static_cast<const char*>(result->mBuffer),
                                   static_cast<std::size_t>(consumed));

                    // Stream the rest of the file's data.
                    result->mContinue(consumed);
                });
        };

        stream(FileStreamDataCallback{std::move(callback)},
               std::move(*file),
               0,
               mFileContent.size());

        // Return a waiter to our caller.
        return notifier->get_future();
    }();

    // Wait for the file's data to be streamed.
    ASSERT_NE(waiter.wait_for(mDefaultTimeout), timeout);

    // Make sure the file was streamed successfully.
    auto computed = waiter.get();

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // Make sure the file's data wasn't corrupted.
    ASSERT_TRUE(compare(*computed, mFileContent, 0, mFileContent.size()));
}

TEST_F(FileServiceTests, streaming_downloads_arent_cancelled_succeeds)
{
    // Open our test file for reading.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Tweak service options.
    mClient->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;

            // All reads are considered long reads.
            options.mImmediateDownloadThreshold = 0;

            return options;
        }());

    // Make sure our download doesn't complete too quickly.
    mClient->setDownloadSpeed(65536);

    // Read some data from the file.
    auto result = execute(readOnce, *file, 0, 1_KiB, StreamReadTag{true});
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*result, mFileContent, 0, result->size()));

    // Wait for our download to complete.
    ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

    // Make sure the download completed.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 1_MiB)));
}

TEST_F(FileServiceTests, touch_on_disk_succeeds)
{
    // Create a file we can modify.
    auto handle = mClient->upload(randomBytes(512), randomName(), mRootHandle);
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Open our file.
    auto file = mClient->fileOpen(*handle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Convenience.
    using std::chrono::minutes;
    using std::chrono::system_clock;

    // Compute a new modification time.
    auto modified = system_clock::to_time_t(system_clock::now() + minutes(5));

    // Update the file's modification time.
    ASSERT_EQ(execute(touch, ApplicationData(), *file, modified), FILE_SUCCESS);

    // Make sure the service reports the file's new modification time.
    ASSERT_EQ(file->info().modified(), modified);

    // Flush the file to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

    // Wait for our file to be present in the cloud.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(file->info().handle());
        },
        mDefaultTimeout));

    // Make sure the file's modification time was updated on disk.
    auto info = mClient->get(file->info().handle());
    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mModified, modified);

    // Set the file's modification time to some time in the past.
    modified -= 1800;

    ASSERT_EQ(execute(touch, ApplicationData(), *file, modified), FILE_SUCCESS);

    // Make sure the service reports the file's new modification time.
    ASSERT_EQ(file->info().modified(), modified);

    // Flush the file to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

    // Wait for the file's new version to be present in the cloud.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(file->info().handle());
        },
        mDefaultTimeout));

    // Make sure the file's modification time was updated on disk.
    info = mClient->get(file->info().handle());
    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mModified, modified);
}

TEST_F(FileServiceTests, touch_succeeds)
{
    // Open a file for modification.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened okay.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can keep track of our file's events.
    auto serviceObserver = observe(mClient->fileService());

    // Get our hands on the file's attributes.
    auto info = file->info();

    // Files should be clean initially.
    ASSERT_FALSE(info.dirty());

    // Latch the file's current access and modification time.
    auto accessed = info.accessed();
    auto modified = info.modified();

    // Convenience.
    ApplicationData appData{1, applicationID};

    // Try and update the file's modification time.
    expect(FileTouchEvent{appData, file->info().id(), modified - 1}, serviceObserver);

    ASSERT_EQ(execute(touch, appData, *file, modified - 1), FILE_SUCCESS);

    // Make sure the file's now considered dirty.
    EXPECT_TRUE(info.dirty());

    // Make sure the file's access time has been updated.
    EXPECT_GE(info.accessed(), accessed);
    EXPECT_GE(info.accessed(), info.modified());

    // Make sure the file's modification time was updated.
    EXPECT_EQ(info.modified(), modified - 1);

    // Make sure we received an event.
    ASSERT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

// A file that's been extended by a no-grow truncate must not have that
// extension uploaded to the cloud.
//
// Windows extends a file's allocation size, rounded up to the volume's
// allocation unit, before it writes any data to that file. Honoring those
// requests would leave the file padded with zeroes which we would then upload
// as if the user had written them.
TEST_F(FileServiceTests, truncate_no_grow_flush_succeeds)
{
    // Generate a name for our file.
    auto name = randomName();

    // Create a new file.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the service where the file is located.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id(), &name](auto id) -> std::optional<FileLocation>
        {
            if (fileID == id)
                return FileLocation{name, mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Generate a little data for us to write to the file.
    auto expected = randomBytes(3);

    // Write our data to the file.
    ASSERT_EQ(execute(write, ApplicationData(), expected.data(), *file, 0, 0, expected.size()),
              FILE_SUCCESS);

    // Extend the file's allocation size as Windows would.
    auto truncated = execute(truncate, ApplicationData(), *file, FILE_TRUNCATE_FLAG_NO_GROW, 4_KiB);
    ASSERT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // The file's size should be the amount of data we wrote.
    ASSERT_EQ(file->info().size(), expected.size());

    // And the region beyond what we wrote must not be considered content.
    //
    // Were it considered content, the flush below wouldn't download anything
    // to fill that region and we'd upload its zeroes to the cloud.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, expected.size())));

    // Flush the file to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

    // Only the data we wrote should've been uploaded.
    auto node = mClient->get(mRootHandle, name);
    ASSERT_EQ(node.errorOr(API_OK), API_OK);
    ASSERT_EQ(node->mSize, static_cast<m_off_t>(expected.size()));
}

TEST_F(FileServiceTests, truncate_no_grow_succeeds)
{
    // Create a file we can safely modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some data for us to write to the file.
    auto data = randomBytes(64_KiB);

    // Write our data to the file.
    ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 0, data.size()),
              FILE_SUCCESS);

    // Convenience.
    auto info = file->info();

    // Make sure the file's size is what we expect.
    ASSERT_EQ(info.size(), data.size());
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 64_KiB)));

    // Latch the file's modification time.
    auto modified = info.modified();

    // A no-grow truncate must never extend the file.
    auto truncated =
        execute(truncate, ApplicationData(), *file, FILE_TRUNCATE_FLAG_NO_GROW, 128_KiB);
    ASSERT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // The file's size, ranges and modification time should be unchanged.
    EXPECT_EQ(info.size(), data.size());
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(0, 64_KiB)));
    EXPECT_EQ(info.modified(), modified);

    // And we should still be able to read back exactly what we wrote.
    auto computed = execute(read, *file, 0, 128_KiB, NormalReadTag{});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(computed->size(), 64_KiB);
    ASSERT_EQ(computed->compare(data), 0);

    // A no-grow truncate must still be able to reduce the file's size.
    truncated = execute(truncate, ApplicationData(), *file, FILE_TRUNCATE_FLAG_NO_GROW, 32_KiB);
    ASSERT_EQ(truncated.errorOr(FILE_SUCCESS), FILE_SUCCESS);

    // The file should've been truncated.
    EXPECT_EQ(info.size(), 32_KiB);
    EXPECT_THAT(file->ranges(), ElementsAre(FileRange(0, 32_KiB)));
    EXPECT_GE(info.modified(), modified);
}

TEST_F(FileServiceTests, truncate_on_disk_succeeds)
{
    // Create a file we can modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can tell the File Service where the file should be uploaded.
    ScopedFileLocationProvider provider(
        [fileID = file->info().id()](auto id) -> std::optional<FileLocation>
        {
            if (fileID == id)
                return FileLocation{randomName(), mRootHandle};

            return std::nullopt;
        },
        mClient->fileService());

    // Extend the file's size.
    FileTruncateResult expected{64_KiB, file->info().size()};
    ASSERT_EQ(execute(truncate, ApplicationData(), *file, 0, 64_KiB), expected);

    // Make sure the File Service is aware of the file's new size.
    EXPECT_EQ(file->info().reportedSize(), 64_KiB);
    EXPECT_EQ(file->info().size(), 64_KiB);

    if (HasFailure())
        return;

    // Flush our file to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

    // Make sure the file's been flushed to the cloud.
    ASSERT_FALSE(file->info().handle().isUndef());

    // Wait for the file to be present in the cloud.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(file->info().handle());
        },
        mDefaultTimeout));

    // Make sure the file's physical size was correct.
    auto info = mClient->get(file->info().handle());

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mSize, static_cast<m_off_t>(file->info().size()));

    // Reduce the file's size.
    expected = {32_KiB, file->info().size()};
    ASSERT_EQ(execute(truncate, ApplicationData(), *file, 0, 32_KiB), expected);

    // Make sure the File Service realizes the file has shrunk.
    EXPECT_EQ(file->info().reportedSize(), 32_KiB);
    EXPECT_EQ(file->info().size(), 32_KiB);

    if (HasFailure())
        return;

    // Flush our changes to the cloud.
    ASSERT_EQ(execute(flush, *file, false), FILE_SUCCESS);

    // Wait for the file's latest version to be present in the cloud.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return mClient->get(file->info().handle());
        },
        mDefaultTimeout));

    // Make sure the file's physical size was correct.
    info = mClient->get(file->info().handle());

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mSize, static_cast<m_off_t>(file->info().size()));
}

TEST_F(FileServiceTests, truncate_with_ranges_succeeds)
{
    // Open the file for truncation.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Reads a range from the file.
    auto read = [&](std::uint64_t offset, std::uint64_t length)
    {
        return execute(testing::read, *file, offset, length, StreamReadTag{true});
    }; // read

    // Download a range from the file.
    auto fetch = [&](std::uint64_t offset, std::uint64_t length)
    {
        return read(offset, length).errorOr(FILE_SUCCESS);
    }; // fetch

    // Truncate the file to a particular size.
    auto truncate = [&](std::uint64_t newSize)
    {
        // The events we expect to receive.
        FileEventVector expected;

        // So we can receive events.
        auto serviceObserver = observe(mClient->fileService());

        // Get our hands on the file's attributes.
        auto info = file->info();

        // Latch the file's current size.
        auto size = info.size();

        // Determine whether the file should become dirty.
        auto dirty = newSize != size;

        // Latch the file's current access time.
        auto accessed = info.accessed();

        // Convenience.
        ApplicationData appData{3, applicationID};

        // Latch the file's current modification time.
        auto modified = info.modified();

        // We should only receive events if the file's size changed.
        if (dirty)
        {
            // Assume the file's size is increasing.
            FileTruncateEvent event{appData, std::nullopt, info.id(), newSize};

            // File's size is actually decreasing.
            if (newSize < size)
                event.mRange.emplace(newSize, size);

            expect(event, serviceObserver);
        }

        // Initiate the truncate request.
        auto result = execute(testing::truncate, appData, *file, 0, newSize);

        // Truncate failed.
        if (!result)
            return result.error();

        // Make sure the file's attributes have been updated.
        EXPECT_EQ(info.dirty(), dirty);
        EXPECT_GE(info.accessed(), accessed);
        EXPECT_GE(info.modified(), modified);
        EXPECT_EQ(info.size(), newSize);
        EXPECT_EQ(result->mNewSize, newSize);
        EXPECT_EQ(result->mOldSize, size);

        // Make sure we received our expected events.
        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

        // One of the above expectations wasn't met.
        if (HasFailure())
            return FILE_FAILED;

        // Let the caller know the truncation was successful.
        return FILE_SUCCESS;
    }; // truncate

    // Read a few ranges from the file.
    EXPECT_EQ(fetch(32_KiB, 32_KiB), FILE_SUCCESS);
    EXPECT_EQ(fetch(96_KiB, 32_KiB), FILE_SUCCESS);
    EXPECT_EQ(fetch(160_KiB, 32_KiB), FILE_SUCCESS);

    // Make sure we have the ranges we requested.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(32_KiB, 64_KiB),
                            FileRange(96_KiB, 128_KiB),
                            FileRange(160_KiB, 192_KiB)));

    // Truncate the file to 256KiB.
    ASSERT_EQ(truncate(256_KiB), FILE_SUCCESS);

    // Existing ranges should be unchanged.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(32_KiB, 64_KiB),
                            FileRange(96_KiB, 128_KiB),
                            FileRange(160_KiB, 192_KiB)));

    // Truncate the file to 160KiB.
    ASSERT_EQ(truncate(160_KiB), FILE_SUCCESS);

    // The range [160, 192] should have been removed.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(32_KiB, 64_KiB), FileRange(96_KiB, 128_KiB)));

    // Truncate the file to 112KiB.
    ASSERT_EQ(truncate(112_KiB), FILE_SUCCESS);

    // The range [96, 128] should become [96, 112].
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(32_KiB, 64_KiB), FileRange(96_KiB, 112_KiB)));

    // Extend the file to 256KiB.
    ASSERT_EQ(truncate(256_KiB), FILE_SUCCESS);

    // The range [96, 112] should become [96, 256].
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(32_KiB, 64_KiB), FileRange(96_KiB, 256_KiB)));
}

TEST_F(FileServiceTests, truncate_without_ranges_succeeds)
{
    // Open the file for truncation.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure the file was opened.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // So we can receive file events.
    auto serviceObserver = observe(mClient->fileService());

    // Get our hands on the file's attributes.
    auto info = file->info();

    // Files should be clean initially.
    ASSERT_FALSE(info.dirty());

    // Make sure the file has no active ranges.
    ASSERT_EQ(file->ranges().size(), 0u);

    // Latch the file's current modification time and size.
    auto modified = info.modified();
    auto size = info.size();

    // Convenience.
    ApplicationData appData{1, applicationID};

    // We should be able to reduce the file's size.
    expect(FileTruncateEvent{appData, FileRange(size / 2, size), info.id(), size / 2},
           serviceObserver);

    FileTruncateResult expected{size / 2, size};
    ASSERT_EQ(execute(truncate, appData, *file, 0, size / 2), expected);

    // Mak sure the file's become dirty.
    EXPECT_TRUE(info.dirty());

    // Make sure the file's modification time and size were updated.
    EXPECT_GE(info.modified(), modified);
    EXPECT_EQ(info.size(), size / 2);

    // The file should still have no active ranges.
    EXPECT_EQ(file->ranges().size(), 0u);

    // Latch the file's current modification time.
    modified = info.modified();

    // We should be able to grow the file's size.
    expect(FileTruncateEvent{appData, std::nullopt, info.id(), size}, serviceObserver);

    expected = {size, size / 2};
    ASSERT_EQ(execute(truncate, appData, *file, 0, size), expected);

    // Make sure the file's attributes were updated.
    EXPECT_GE(info.modified(), modified);
    EXPECT_EQ(info.size(), size);

    // There should be a single active range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(size / 2, size)));

    // Make sure we can still read the file's content.
    auto result = execute(read, *file, 0, size, StreamReadTag{true});

    // Make sure the read succeeded.
    ASSERT_EQ(result.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(result->size(), static_cast<std::size_t>(size));

    // Convenience.
    auto length = size / 2;
    auto npos = std::string::npos;

    // Make sure we read what we expected.
    EXPECT_EQ(mFileContent.compare(0, length, *result, 0, length), 0);
    EXPECT_EQ(result->find_first_not_of('\0', length), npos);

    // Make sure we received the events we expected.
    ASSERT_TRUE(satisfied(mDefaultTimeout, serviceObserver));
}

TEST_F(FileServiceTests, write_cancels_orphan_reads)
{
    // Open our test file.
    auto file = mClient->fileOpen(mFileHandle);
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some data to write to our file.
    auto expected = randomBytes(512_KiB);

    // Initiate a read of the file's data.
    //
    // We're not using the read(...) helper function in this case because we
    // don't really care if we get all of the data we've asked for.
    auto read = readOnce(*file, 0, 1_MiB, StreamReadTag{true});

    // Write our generated data to the file.
    //
    // This should cancel an orphan read that resulted when our read above
    // completed with only a subset of the requested data.
    ASSERT_EQ(execute(write, ApplicationData(), expected.data(), *file, 0, 0, expected.size()),
              FILE_SUCCESS);

    // Make sure our read completed.
    ASSERT_NE(read.wait_for(mDefaultTimeout), timeout);

    // Make sure the data we read was valid.
    auto computed = read.get();

    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    EXPECT_FALSE(mFileContent.compare(0, computed->size(), *computed));
}

TEST_F(FileServiceTests, write_no_grow_succeeds)
{
    // Create a file that we can safely modify.
    auto file = mClient->fileCreate();
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Generate some data to write to our file.
    auto data = randomBytes(256_KiB);

    // Write some data to our file.
    ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 0, data.size()),
              FILE_SUCCESS);

    // Make sure we can read back what we wrote.
    auto computed = execute(read, *file, 0, data.size(), NormalReadTag{});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_TRUE(compare(*computed, data, 0, data.size()));

    // Make sure the file's size has been updated.
    ASSERT_EQ(file->info().size(), data.size());

    // Write more data to the file but specify it's size shouldn't change.
    ASSERT_EQ(execute(write,
                      ApplicationData(),
                      data.data(),
                      *file,
                      FILE_WRITE_FLAG_NO_GROW,
                      128_KiB,
                      data.size()),
              FILE_SUCCESS);

    // Make sure we can read back what we wrote.
    computed = execute(read, *file, 128_KiB, data.size(), NormalReadTag{});
    ASSERT_EQ(computed.errorOr(FILE_SUCCESS), FILE_SUCCESS);
    ASSERT_EQ(computed->size(), 128_KiB);
    ASSERT_EQ(data.compare(0, 131072, *computed), 0);

    // Make sure the file's size didn't change.
    ASSERT_EQ(file->info().size(), data.size());
}

TEST_F(FileServiceTests, write_succeeds)
{
    // File content that's updated as we write.
    auto expected = mFileContent;

    // Open a file for writing.
    auto file = mClient->fileOpen(mFileHandle);

    // Make sure we could actually open the file.
    ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // No minimum range size.
    mClient->fileService().serviceOptions(
        [&]()
        {
            auto options = DefaultOptions;
            options.mMinimumRangeSize = 0;
            return options;
        }());

    // Read content from the file and make sure it matches our expectations.
    auto read = [&](std::uint64_t offset, std::uint64_t length)
    {
        // Try and read content from our file.
        auto result = execute(testing::read, *file, offset, length, StreamReadTag{true});

        // Read failed.
        if (!result)
            return result.error();

        // Content isn't what we expected.
        if (!compare(*result, expected, offset, length))
            return FILE_FAILED;

        // Content satisfies our expectations.
        return FILE_SUCCESS;
    }; // read

    // Write content to our file.
    auto write = [&](const void* content, std::uint64_t offset, std::uint64_t length)
    {
        // So we can receive events.
        auto serviceObserver = observe(mClient->fileService());

        // Get our hands on the file's information.
        auto info = file->info();

        // Latch the file's current access time.
        auto accessed = info.accessed();

        // Latch the file's current modification time and size.
        auto modified = info.modified();

        // Convenience.
        ApplicationData appData{4, applicationID};

        // Try and write content to our file.
        expect(FileWriteEvent{appData, FileRange(offset, offset + length), info.id()},
               serviceObserver);

        auto result = execute(testing::write, appData, content, *file, 0, offset, length);

        // Write failed.
        if (result != FILE_SUCCESS)
            return result;

        // Compute size of local file content.
        auto size = std::max<std::uint64_t>(expected.size(), offset + length);

        // Extend local file content as necessary.
        expected.resize(static_cast<std::size_t>(size));

        // Copy written content into our local file content buffer.
        std::memcpy(&expected[offset], content, length);

        // Make sure the file's become dirty.
        EXPECT_TRUE(info.dirty());

        // Make sure the file's access time has been updated.
        EXPECT_GE(info.accessed(), accessed);

        // Make sure the file's modification time hasn't gone backwards.
        EXPECT_GE(info.modified(), modified);

        // Make sure the file's size has been updated correctly.
        EXPECT_EQ(info.size(), size);

        // Make sure we received the events we wanted.
        EXPECT_TRUE(satisfied(mDefaultTimeout, serviceObserver));

        // One or more of our expectations weren't satisfied.
        if (HasFailure())
            return FILE_FAILED;

        // Let our caller know the write was successful.
        return FILE_SUCCESS;
    }; // write

    // Generate some content for us to write to the file.
    auto computed = randomBytes(256u * 1024);

    // Write 64KiB to the file.
    ASSERT_EQ(write(computed.data(), 64_KiB, 64_KiB), FILE_SUCCESS);

    // Make sure we can read back what we wrote.
    ASSERT_EQ(read(64_KiB, 64_KiB), FILE_SUCCESS);

    // And that the file has a single range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(64_KiB, 128_KiB)));

    // Read 128KiB from the file.
    //
    // This should cause us to download the first 64KiB of the file.
    ASSERT_EQ(read(0, 128_KiB), FILE_SUCCESS);

    // We should have a single 128KiB range.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 128_KiB)));

    // Read 128KiB from the file.
    //
    // This should cause the download of two new ranges.
    ASSERT_EQ(read(192_KiB, 64_KiB), FILE_SUCCESS);
    ASSERT_EQ(read(320_KiB, 64_KiB), FILE_SUCCESS);

    // We should now have three ranges.
    ASSERT_THAT(file->ranges(),
                ElementsAre(FileRange(0, 128_KiB),
                            FileRange(192_KiB, 256_KiB),
                            FileRange(320_KiB, 384_KiB)));

    // Write 192KiB to the file.
    ASSERT_EQ(write(computed.data(), 160_KiB, 192_KiB), FILE_SUCCESS);

    // We should now have two ranges.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 128_KiB), FileRange(160_KiB, 384_KiB)));

    // Read 384KiB from the file.
    //
    // This should cause us to download another range.
    ASSERT_EQ(read(0, 384_KiB), FILE_SUCCESS);

    // Which should coalesce with all the other ranges.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 384_KiB)));

    // Make sure writes can extend the file's size.
    ASSERT_EQ(write(computed.data(), 2_MiB, 64_KiB), FILE_SUCCESS);

    // We should now have two ranges.
    ASSERT_THAT(file->ranges(), ElementsAre(FileRange(0, 384_KiB), FileRange(1024_KiB, 2112_KiB)));

    // Make sure we can read back what we wrote.
    ASSERT_EQ(read(2_MiB, 64_KiB), FILE_SUCCESS);
}

bool FileServiceTests::cleanup()
{
    // Save the client's session.
    auto sessionToken = mClient->sessionToken();

    // Make sure the client was logged in.
    EXPECT_EQ(sessionToken.errorOr(API_OK), API_OK);

    // Client wasn't logged in.
    if (HasFailure())
        return false;

    // Where is the service storing this user's data?
    auto storagePath = mClient->fileService().userStoragePath();

    // Make sure we could retrieve the user's storage path.
    EXPECT_EQ(storagePath.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Couldn't retrieve the user's storage path.
    if (HasFailure())
        return false;

    // Log the client out but keep our session alive.
    EXPECT_EQ(mClient->logout(true), API_OK);

    // Couldn't log the client out.
    if (HasFailure())
        return false;

    std::error_code errorcode;

    // Purge the user's cached files and metadata.
    std::filesystem::remove_all(Path(*storagePath), errorcode);

    // Make sure we didn't encounter any errors.
    EXPECT_FALSE(errorcode);

    // Couldn't remove the user's cached files and metadata.
    if (HasFailure())
        return false;

    // Log the client back in.
    EXPECT_EQ(mClient->login(*sessionToken), API_OK);

    // Let our caller know if we could log the client in.
    return !HasFailure();
}

void FileServiceTests::SetUp()
{
    ScopedWatch watch(mWatchdog, MaxTestRunTime);

    SingleClientTest::SetUp();

    // Purge all of the user's cached files and metadata.
    ASSERT_TRUE(cleanup());

    // Make sure the service's options are in a known state.
    mClient->fileService().reclaimOptions(DefaultReclaimOptions);
    mClient->fileService().serviceOptions(DefaultOptions);

    // Make sure transfers proceed at full speed.
    mClient->setDownloadSpeed(0);
    mClient->setUploadSpeed(0);

    // Make sure the client uses versioning unless disabled explicitly.
    mClient->useVersioning(true);

    // Don't disarm the watchdog.
    watch.release();
}

void FileServiceTests::SetUpTestSuite()
{
    ScopedWatch watch(mWatchdog, MaxTestSetupTime);

    SingleClientTest::SetUpTestSuite();

    // Make sure the test root is clean.
    ASSERT_THAT(mClient->remove("/z"), AnyOf(API_FUSE_ENOTFOUND, API_OK));

    // Recreate the test root.
    auto rootHandle = mClient->makeDirectory("z", "/");
    ASSERT_EQ(rootHandle.errorOr(API_OK), API_OK);

    // Generate content for our test file.
    mFileContent = randomBytes(1_MiB);

    // Generate a name for our test file.
    mFileName = randomName();

    // Upload our content to the cloud.
    auto fileHandle = mClient->upload(mFileContent, mFileName, *rootHandle);
    ASSERT_EQ(fileHandle.errorOr(API_OK), API_OK);

    // Latch the file's handle for later use.
    mFileHandle = *fileHandle;

    // Latch the root handle for later use.
    mRootHandle = *rootHandle;

    // Generate link.
    auto link = mClient->getPublicLink(*rootHandle);
    ASSERT_EQ(link.errorOr(API_OK), API_OK);

    // Make sure the service logs *everything*.
    logger().logLevel(logDebug);
}

void FileServiceTests::TearDown()
{
    // Disarm the watchdog.
    mWatchdog.disarm();
}

auto append(const ApplicationData& applicationData,
            const void* buffer,
            File file,
            std::uint64_t length) -> std::future<FileResultOr<FileWriteResult>>
{
    // So we can signal when the request has completed.
    auto notifier = makeSharedPromise<FileResultOr<FileWriteResult>>();

    // So our caller can wait until the request is completed.
    auto waiter = notifier->get_future();

    // Execute an append request.
    file.append(
        applicationData,
        buffer,
        [=](auto result)
        {
            notifier->set_value(result);
        },
        0,
        length);

    // Return waiter to our caller.
    return waiter;
}

auto appendVerified(const ApplicationData& applicationData,
                    const void* buffer,
                    File file,
                    std::uint64_t length) -> std::future<FileResultOr<FileWriteResult>>
{
    // So we can signal when the append has completed.
    auto notifier = makeSharedPromise<FileResultOr<FileWriteResult>>();

    // So our caller can wait until the append has completed.
    auto waiter = notifier->get_future();

    // Try and perform the append, verifying the file's content first.
    file.append(
        applicationData,
        buffer,
        [=](auto result)
        {
            notifier->set_value(result);
        },
        FILE_APPEND_FLAG_VERIFY,
        length);

    // Return the waiter to our caller.
    return waiter;
}

bool compare(const std::string& computed,
             const std::string& expected,
             std::uint64_t offset,
             std::uint64_t length)
{
    // Convenience.
    std::uint64_t size = expected.size();

    // Offset and/or length is out of bounds.
    if (offset + length > size)
        return false;

    // Content is smaller than expected.
    if (computed.size() != length)
        return false;

    // Make sure the content matches our file.
    return !expected.compare(offset, length, computed);
}

bool contains(const FileRangeVector& expected, const FileRangeSet& ranges)
{
    auto current = std::begin(expected);
    auto end = std::end(expected);

    // If one input is empty so should the other.
    if ((current == end) != ranges.empty())
        return false;

    // Check that each range in [current, end) is fully contained by ranges.
    while (current != end && gaps(ranges, *current).empty())
        ++current;

    // Let our caller know if ranges fully contains each range in expected.
    return current == end;
}

template<typename Function, typename... Parameters>
auto execute(Function&& function, Parameters&&... arguments)
    -> std::enable_if_t<IsAsynchronousFunctionCallV<Function, Parameters...>,
                        AsynchronousFunctionCallResultT<Function, Parameters...>>
{
    // Execute function to kick off our request.
    auto waiter =
        std::invoke(std::forward<Function>(function), std::forward<Parameters>(arguments)...);

    // Figure out the function's result type.
    using Result = decltype(waiter.get());

    // Request timed out.
    if (waiter.wait_for(std::chrono::minutes(4)) == timeout)
        return Result(GenerateFailure<Result>::value());

    // Return result to our caller.
    return waiter.get();
}

auto fetch(File file) -> std::future<FileResult>
{
    // So we can signal when the request has completed.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until the request has completed.
    auto waiter = notifier->get_future();

    // Execute the fetch request.
    file.fetch(
        [=](auto result)
        {
            notifier->set_value(result);
        },
        0);

    // Return waiter to our caller.
    return waiter;
}

auto fetchVerified(File file) -> std::future<FileResult>
{
    // So we can signal when the request has completed.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until the request has completed.
    auto waiter = notifier->get_future();

    // Execute the verified fetch request.
    file.fetch(
        [=](auto result)
        {
            notifier->set_value(result);
        },
        FILE_FETCH_FLAG_VERIFY);

    // Return waiter to our caller.
    return waiter;
}

auto fetchBarrier(File file) -> std::future<FileResult>
{
    // So we can signal when all fetches have completed.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until all fetches have completed.
    auto waiter = notifier->get_future();

    // Execute the fetch request.
    file.fetchBarrier(
        [=]()
        {
            notifier->set_value(FILE_SUCCESS);
        });

    // Return waiter to our caller.
    return waiter;
}

auto flush(File file, bool cancelOnWrite) -> std::future<FileResult>
{
    // So we can signal when the flush has completed.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until the request has completed.
    auto waiter = notifier->get_future();

    // Execute the flush request.
    file.flush(
        [file, notifier](auto result)
        {
            notifier->set_value(result);
        },
        cancelOnWrite);

    // Return waiter to our caller.
    return waiter;
}

FileIDVector idsInDatabase(const LocalPath& databasePath, const std::string& table)
{
    // Convenience.
    using common::Database;

    // Open the service's database.
    Database database(logger(), databasePath);

    // Retrieve the ID of each row in the table.
    auto query = database.query();

    query = "select id from " + table;

    FileIDVector ids;

    for (query.execute(); query; ++query)
        ids.emplace_back(query.field("id").get<FileID>());

    // Return the IDs to our caller.
    return ids;
}

void markRemovedInDatabase(const LocalPath& databasePath)
{
    // Convenience.
    using common::Database;

    // Open the service's database.
    Database database(logger(), databasePath);

    // Mark every file as removed.
    auto query = database.query();

    query = "update files set removed = 1";
    query.execute();
}

auto read(File file,
          std::uint64_t offset,
          std::uint64_t length,
          ReadTag tag) -> std::future<FileResultOr<std::string>>
{
    struct ReadContext;

    // Convenience.
    using ReadContextPtr = std::shared_ptr<ReadContext>;

    // Tracks state necessary for our read.
    struct ReadContext
    {
        ReadContext(File file, std::uint64_t length, ReadTag tag):
            mBuffer(),
            mFile(std::move(file)),
            mLength(length),
            mNotifier(),
            mOffset(0u),
            mTag(tag)
        {}

        // Called when we've received content.
        void onRead(ReadContextPtr& context, FileResultOr<FileReadResult> result)
        {
            // Couldn't read content.
            if (!result)
                return mNotifier.set_value(unexpected(result.error()));

            // Convenience.
            auto& source = result->mSource;

            // No more content to read.
            if (!result->mLength)
                return mNotifier.set_value(std::move(mBuffer));

            // Extend buffer as needed.
            mBuffer.resize(mOffset + result->mLength);

            // Try and copy the content to our buffer.
            auto [count, _] = source.read(&mBuffer[mOffset], 0, result->mLength);

            // Couldn't copy the content to our buffer.
            if (count != result->mLength)
                return mNotifier.set_value(unexpected(FILE_FAILED));

            // Bump our offset and length.
            mOffset += count;
            mLength -= count;

            // Read remaining content, if any.
            mFile.read(
                std::bind(&ReadContext::onRead, this, std::move(context), std::placeholders::_1),
                0,
                result->mOffset + count,
                mLength,
                mTag);
        }

        // Where we'll store content.
        std::string mBuffer;

        // What file are we reading from?
        File mFile;

        // How much content are we reading?
        std::uint64_t mLength;

        // Who should we notify when the read is complete?
        std::promise<FileResultOr<std::string>> mNotifier;

        // Where in the file are we reading from?
        std::uint64_t mOffset;

        // What kind of read are we performing?
        ReadTag mTag;
    }; // ReadContext

    // Compute tag for subsequent reads.
    auto next = std::visit(overloaded{[](const NormalReadTag&)
                                      {
                                          return ReadTag{NormalReadTag{}};
                                      },
                                      [](const StreamReadTag&)
                                      {
                                          return ReadTag{StreamReadTag{false}};
                                      }},
                           tag);

    // Create a context to track our read state.
    auto context = std::make_shared<ReadContext>(file, length, next);

    // Get our hands on the context's future.
    auto waiter = context->mNotifier.get_future();

    // Kick off the read.
    file.read(
        std::bind(&ReadContext::onRead, context.get(), std::move(context), std::placeholders::_1),
        0,
        offset,
        length,
        tag);

    // Return waiter to our caller.
    return waiter;
}

auto readOnce(File file,
              std::uint64_t offset,
              std::uint64_t length,
              ReadTag readTag) -> std::future<FileResultOr<std::string>>
{
    // So we can signal when the read has completed.
    auto notifier = makeSharedPromise<FileResultOr<std::string>>();

    // So our caller can wait until the read has completed.
    auto waiter = notifier->get_future();

    // Try and perform the read.
    file.read(
        [notifier](auto&& result)
        {
            // Couldn't read any data.
            if (!result)
                return notifier->set_value(unexpected(result.error()));

            std::string buffer;

            // Preallocate necessary buffer space.
            buffer.resize(result->mLength);

            // Try and copy data into our buffer.
            auto [count, _] = result->mSource.read(buffer.data(), 0, result->mLength);

            // Couldn't copy all of the data into our buffer.
            if (count < result->mLength)
                return notifier->set_value(unexpected(FILE_FAILED));

            // Transmit buffer to our waiter.
            notifier->set_value(std::move(buffer));
        },
        0,
        offset,
        length,
        readTag);

    // Return the waiter to our caller.
    return waiter;
}

auto readVerified(File file,
                  std::uint64_t offset,
                  std::uint64_t length) -> std::future<FileResultOr<std::string>>
{
    // So we can signal when the read has completed.
    auto notifier = makeSharedPromise<FileResultOr<std::string>>();

    // So our caller can wait until the read has completed.
    auto waiter = notifier->get_future();

    // Try and perform the read, verifying the file's content first.
    file.read(
        [notifier](auto&& result)
        {
            // Couldn't read any data.
            if (!result)
                return notifier->set_value(unexpected(result.error()));

            std::string buffer;

            // Preallocate necessary buffer space.
            buffer.resize(result->mLength);

            // Try and copy data into our buffer.
            auto [count, _] = result->mSource.read(buffer.data(), 0, result->mLength);

            // Couldn't copy all of the data into our buffer.
            if (count < result->mLength)
                return notifier->set_value(unexpected(FILE_FAILED));

            // Transmit buffer to our waiter.
            notifier->set_value(std::move(buffer));
        },
        FILE_READ_FLAG_VERIFY,
        offset,
        length,
        NormalReadTag{});

    // Return the waiter to our caller.
    return waiter;
}

auto reclaim(File file) -> std::future<FileResultOr<std::uint64_t>>
{
    // So we can notify our waiter when the request completes.
    auto notifier = makeSharedPromise<FileResultOr<std::uint64_t>>();

    // So our caller can wait until the request completes.
    auto waiter = notifier->get_future();

    // Try and reclaim this file's storage.
    file.reclaim(
        [notifier](FileResultOr<std::uint64_t> result)
        {
            notifier->set_value(result);
        });

    // Return the waiter to our caller.
    return waiter;
}

auto reclaimAll(ClientPtr& client) -> std::future<FileServiceResultOr<std::uint64_t>>
{
    // Sanity.
    assert(client);

    // So we can notify our client when files have been reclaimed.
    auto notifier = makeSharedPromise<FileServiceResultOr<std::uint64_t>>();

    // So our caller can wait until files have been reclaimed.
    auto waiter = notifier->get_future();

    // Try and reclaim zero or more files.
    client->fileService().reclaim(
        [notifier](auto result)
        {
            notifier->set_value(result);
        });

    // Return the waiter to our caller.
    return waiter;
}

auto remove(File file, bool serviceOnly) -> std::future<FileResult>
{
    // So we can notify our caller when the file has been removed.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait for the file to be removed.
    auto waiter = notifier->get_future();

    // Try and remove the file.
    file.remove(
        [notifier](auto result)
        {
            notifier->set_value(result);
        },
        serviceOnly);

    // Return the waiter to our caller.
    return waiter;
}

void shrinkCacheFile(bool dirty, ShrunkCacheFile& result)
{
    // Generate a name for our client.
    const auto name = "file_service_" + randomName();

    // Create a client we can safely logout.
    auto client = FileServiceTests::CreateClient(name);
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(0), API_OK);

    // Create a file for us to open.
    auto content = randomBytes(1_MiB);
    const auto handle = client->upload(content, randomName(), "/z");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Tweak service options.
    client->fileService().serviceOptions(
        []()
        {
            auto options = DefaultOptions;

            // Don't pin files in memory.
            options.mFileContextReleaseDelay = std::chrono::seconds::zero();

            // Only download what we explicitly request.
            options.mImmediateDownloadThreshold = 1_MiB;
            options.mMinimumRangeSize = 0u;

            // Make sure any modifications aren't flushed behind our back.
            options.mMaximumFileFlushDelay = std::chrono::hours(1);
            options.mMinimumFileFlushDelay = std::chrono::hours(1);

            return options;
        }());

    // Convenience.
    const auto id = FileID::from(*handle);

    // Make sure our test file is partly cached.
    {
        // Open our test file for reading.
        auto file = client->fileOpen(id);
        ASSERT_EQ(file.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

        // Read a few ranges so that the file is partly cached.
        read(*file, 0, 256_KiB, StreamReadTag{false});
        read(*file, 320_KiB, 128_KiB, StreamReadTag{false});
        read(*file, 480_KiB, 128_KiB, StreamReadTag{false});
        read(*file, 672_KiB, 128_KiB, StreamReadTag{false});

        // Wait for all of our reads to complete.
        ASSERT_EQ(execute(fetchBarrier, *file), FILE_SUCCESS);

        // Modify the file so that it's dirty.
        if (dirty)
        {
            const auto data = randomBytes(64_KiB);

            ASSERT_EQ(execute(write, ApplicationData(), data.data(), *file, 0, 0, 64_KiB),
                      FILE_SUCCESS);
            ASSERT_TRUE(file->info().dirty());
        }

        // Make sure our ranges are on disk.
        ASSERT_THAT(file->ranges(),
                    ElementsAre(FileRange(0, 256_KiB),
                                FileRange(320_KiB, 448_KiB),
                                FileRange(480_KiB, 608_KiB),
                                FileRange(672_KiB, 800_KiB)));
    }

    // Retrieve the client's session token.
    const auto session = client->sessionToken();
    ASSERT_EQ(session.errorOr(API_OK), API_OK);

    // Log the client out, taking care to keep our session alive.
    ASSERT_EQ(client->logout(true), API_OK);

    // Log the client back in.
    ASSERT_EQ(client->login(*session), API_OK);

    // Figure out where our file's data is being stored in the cache.
    const auto path = client->fileService().userFilePath(id);

    // Make sure we could get the file's path.
    ASSERT_EQ(path.errorOr(FILE_SERVICE_SUCCESS), FILE_SERVICE_SUCCESS);

    // Truncate the file to 512KiB.
    std::filesystem::resize_file(Path(*path), 512_KiB);

    // Return the file to our caller.
    result.mClient = std::move(client);
    result.mContent = std::move(content);
    result.mID = id;
}

auto touch(const ApplicationData& applicationData,
           File file,
           std::int64_t modified) -> std::future<FileResult>
{
    // So we can notify our waiter when the request completes.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until the request completes.
    auto waiter = notifier->get_future();

    // Try and touch the file.
    file.touch(
        applicationData,
        [notifier](FileResult result)
        {
            notifier->set_value(result);
        },
        0,
        modified);

    // Return the waiter to our caller.
    return waiter;
}

auto touchVerified(const ApplicationData& applicationData,
                   File file,
                   std::int64_t modified) -> std::future<FileResult>
{
    // So we can notify our waiter when the request completes.
    auto notifier = makeSharedPromise<FileResult>();

    // So our caller can wait until the request completes.
    auto waiter = notifier->get_future();

    // Try and touch the file, verifying its content first.
    file.touch(
        applicationData,
        [notifier](FileResult result)
        {
            notifier->set_value(result);
        },
        FILE_TOUCH_FLAG_VERIFY,
        modified);

    // Return the waiter to our caller.
    return waiter;
}

FileRangeSet toSet(const FileRangeVector& ranges)
{
    return FileRangeSet(ranges.begin(), ranges.end());
}

bool verifiedInDatabase(const LocalPath& databasePath, FileID id)
{
    // Convenience.
    using common::Database;

    // Open the service's database.
    Database database(logger(), databasePath);

    // Look up the file's verification state.
    auto query = database.query();

    query = "select verified from files where id = :id";

    query.param(":id").set(id);

    // File isn't in the database.
    if (!query.execute())
        return false;

    // Let our caller know whether the file's been verified.
    return query.field("verified").get<bool>();
}

auto truncate(const ApplicationData& applicationData,
              File file,
              FileTruncateFlags flags,
              std::uint64_t newSize) -> std::future<FileResultOr<FileTruncateResult>>
{
    // So we can notify our waiter when the request completes.
    auto notifier = makeSharedPromise<FileResultOr<FileTruncateResult>>();

    // So our caller can wait until the request completes.
    auto waiter = notifier->get_future();

    // Try and truncate the file.
    file.truncate(
        applicationData,
        [notifier](auto result)
        {
            notifier->set_value(result);
        },
        flags,
        newSize);

    // Return the waiter to our caller.
    return waiter;
}

auto write(const ApplicationData& applicationData,
           const void* buffer,
           File file,
           FileWriteFlags flags,
           std::uint64_t offset,
           std::uint64_t length) -> std::future<FileResult>
{
    struct WriteContext;

    // Convenience.
    using WriteContextPtr = std::shared_ptr<WriteContext>;

    // Tracks state necessary for our write.
    struct WriteContext
    {
        WriteContext(const ApplicationData& applicationData,
                     const void* buffer,
                     File file,
                     FileWriteFlags flags,
                     std::uint64_t length):
            mApplicationData(applicationData),
            mBuffer(static_cast<const std::uint8_t*>(buffer)),
            mFile(std::move(file)),
            mFlags(flags),
            mLength(length)
        {}

        // Called when we've written file content.
        void onWrite(WriteContextPtr& context, FileResultOr<FileWriteResult> result)
        {
            // Couldn't write content.
            if (!result)
                return mNotifier.set_value(result.error());

            // No more content to write.
            if (!result->mLength)
                return mNotifier.set_value(FILE_SUCCESS);

            // Bump buffer and length.
            mBuffer += result->mLength;
            mLength -= result->mLength;

            // Write remaning content, if any.
            mFile.write(
                mApplicationData,
                mBuffer,
                std::bind(&WriteContext::onWrite, this, std::move(context), std::placeholders::_1),
                mFlags,
                result->mLength + result->mOffset,
                mLength);
        }

        // Application-specific data associated with this write.
        ApplicationData mApplicationData;

        // The content we want to write.
        const std::uint8_t* mBuffer;

        // What file we should write content to.
        File mFile;

        // What flags should we use when performing the write?
        FileWriteFlags mFlags;

        // How much content we should write to our file.
        std::uint64_t mLength;

        // Who should we notify when the write is complete?
        std::promise<FileResult> mNotifier;
    }; // WriteContext

    // Create a context to track our write state.
    auto context = std::make_shared<WriteContext>(applicationData, buffer, file, flags, length);

    // Get our hands on the context's future.
    auto waiter = context->mNotifier.get_future();

    // Kick off the write.
    file.write(
        applicationData,
        buffer,
        std::bind(&WriteContext::onWrite, context.get(), std::move(context), std::placeholders::_1),
        flags,
        offset,
        length);

    // Return waiter to our caller.
    return waiter;
}

} // testing
} // file_service
} // mega
