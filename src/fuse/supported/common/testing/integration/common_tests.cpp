#include "sdk_test_data_provider.h"

#include <mega/common/error_or.h>
#include <mega/common/node_info.h>
#include <mega/common/testing/cloud_path.h>
#include <mega/common/testing/file.h>
#include <mega/common/utility.h>
#include <mega/file_service/file.h>
#include <mega/file_service/file_result.h>
#include <mega/file_service/file_service.h>
#include <mega/file_service/file_service_result_or.h>
#include <mega/fuse/common/constants.h>
#include <mega/fuse/common/inode_info.h>
#include <mega/fuse/common/mount_event.h>
#include <mega/fuse/common/mount_event_type.h>
#include <mega/fuse/common/mount_info.h>
#include <mega/fuse/common/mount_result.h>
#include <mega/fuse/common/testing/client.h>
#include <mega/fuse/common/testing/mount_event_observer.h>
#include <mega/fuse/common/testing/printers.h>
#include <mega/fuse/common/testing/test_base.h>
#include <mega/fuse/common/testing/utility.h>
#include <mega/fuse/platform/platform.h>
#include <mega/fuse/platform/testing/wrappers.h>

#include <filesystem>
#include <set>
#include <string>

namespace mega
{
namespace fuse
{
namespace testing
{

struct FUSECommonTests: TestBase
{}; // FUSECommonTests

using namespace common;
using common::testing::File;
using common::testing::Path;
using common::testing::randomBytes;
using common::testing::randomName;
using common::testing::waitFor;

// Create a client with a persistent mount of /x/s below its storage path.
static Test::ClientPtr createMountedClient(MountInfo& mount, const std::string& name)
{
    auto client = Test::CreateClient(name);

    if (!client)
        return nullptr;

    // Log the client in.
    if (client->login(1) != API_OK)
        return nullptr;

    auto handle = client->handle("/x/s");

    if (!handle)
        return nullptr;

    // Describe the mount.
    mount.mHandle = *handle;
    mount.name("s");
    mount.mFlags.mPersistent = true;
    mount.mPath = client->storagePath() / "s";

    UNIX_ONLY(fs::create_directories(Path(mount.mPath)));

    // Add and enable the mount.
    if (client->addMount(mount) != MOUNT_SUCCESS)
        return nullptr;

    if (client->enableMount(mount.name(), false) != MOUNT_SUCCESS)
        return nullptr;

    return client;
}

// Disable a client's mounts and wait for them to be disabled.
static bool disableMounts(Client& client, const MountInfo& mount, std::chrono::minutes timeout)
{
    auto observer = client.mountEventObserver();

    observer->expect({mount.name(), MOUNT_SUCCESS, MOUNT_DISABLED});

    if (client.disableMounts(false) != MOUNT_SUCCESS)
        return false;

    return observer->wait(timeout);
}

// Push a file's content to the cloud via the File Service.
static bool flushViaFileService(Client& client, const Path& path, std::chrono::minutes timeout)
{
    using file_service::FILE_SUCCESS;
    using file_service::FileResult;

    // Which file are we flushing?
    auto info = client.describe(path);

    if (!info)
        return false;

    // Open the file for IO.
    auto file = client.fileService().open(info->mID);

    if (!file)
        return false;

    // Flush the file.
    auto notifier = makeSharedPromise<FileResult>();
    auto waiter = notifier->get_future();

    file->flush(
        [notifier](auto result)
        {
            notifier->set_value(result);
        },
        false);

    // Wait for the flush to complete.
    if (waiter.wait_for(timeout) == std::future_status::timeout)
        return false;

    return waiter.get() == FILE_SUCCESS;
}

// True if name is present in a directory's listing.
static bool listed(const Path& path, const std::string& name)
{
    std::error_code error;
    auto result = false;

    for (auto& entry: fs::directory_iterator(path, error))
        result |= entry.path().filename() == name;

    return result && !error;
}

// Purge every inode from memory while retaining the client's local state.
//
// Disables the client's mounts so the kernel forgets its inodes, logs the
// client out and back in again so the FUSE service is recreated and then
// re-enables the mount.
static bool purgeInodes(Client& client, const MountInfo& mount, std::chrono::minutes timeout)
{
    if (!disableMounts(client, mount, timeout))
        return false;

    auto sessionToken = client.sessionToken();

    if (!sessionToken)
        return false;

    if (client.logout(true) != API_OK)
        return false;

    if (client.login(*sessionToken) != API_OK)
        return false;

    return client.enableMount(mount.name(), false) == MOUNT_SUCCESS;
}

// Wait for a file to appear in the cloud and return its handle.
static bool
    waitForFile(Client& client, const char* path, NodeHandle& handle, std::chrono::minutes timeout)
{
    return waitFor(
        [&]()
        {
            auto info = client.get(path);

            if (!info || info->mIsDirectory)
                return false;

            handle = info->mHandle;

            return true;
        },
        timeout);
}

// Rewrite a locally created file that has already been uploaded and make
// sure the new content reaches the cloud. Then remove the file and make sure
// it stays gone once inodes have been purged from memory again.
//
// Verifies that the file's inode is bound to the file's local state whichever
// way the inode was instantiated. Callers should wrap this in
// ASSERT_NO_FATAL_FAILURE(...).
static void rewriteAndRemove(Client& client,
                             const MountInfo& mount,
                             const Path& directory,
                             const std::string& name,
                             const char* cloudPath,
                             handle id,
                             std::chrono::minutes timeout)
{
    // Convenience.
    auto path = directory / name;

    // Rewrite the file's content.
    auto data = randomBytes(64);

    ASSERT_TRUE(makeFile(path, data));

    // The file's ID should be unchanged.
    EXPECT_EQ(fsidOf(path), id);

    // The new content should be readable.
    EXPECT_EQ(readFile(path), data);

    // Upload the new content.
    ASSERT_TRUE(flushViaFileService(client, path, timeout));

    // The cloud should see the new content.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            auto info = client.get(cloudPath);

            return info && !info->mIsDirectory && info->mSize == static_cast<m_off_t>(data.size());
        },
        timeout));

    // Remove the file.
    std::error_code error;

    ASSERT_TRUE(fs::remove(path, error));
    ASSERT_FALSE(error);

    // The file should disappear from the cloud.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !client.get(cloudPath);
        },
        timeout));

    // The file should stay gone once inodes are purged again.
    ASSERT_TRUE(purgeInodes(client, mount, timeout));

    EXPECT_FALSE(listed(directory, name));
    EXPECT_FALSE(fs::exists(path, error));
    EXPECT_FALSE(error);
}

// How a purged inode is brought back into memory.
enum InstantiateBy : std::size_t
{
    // By looking the file up by name.
    INSTANTIATE_BY_LOOKUP,
    // By listing the file's parent directory.
    INSTANTIATE_BY_READDIR
}; // InstantiateBy

// A file created locally is assigned a synthetic inode ID. Once uploaded and
// purged from memory, it must keep that ID however its inode is instantiated,
// the other way of reaching it must agree, and it must remain bound to its
// local state: writes must land in the same file and reach the cloud, and
// removing it must remove it from the cloud for good.
//
// Callers should wrap this in ASSERT_NO_FATAL_FAILURE(...).
static void checkLocalFileRetainsID(InstantiateBy instantiateBy, std::chrono::minutes timeout)
{
    // Create a new client so not to interfere with later tests.
    MountInfo mount;

    auto client = createMountedClient(mount, "inode_id_" + randomName());
    ASSERT_TRUE(client);

    // Create a new file.
    auto sPath = client->storagePath() / "s";
    auto sfxPath = sPath / "sfx";

    ASSERT_TRUE(makeFile(sfxPath, 32));

    // Capture the file's ID.
    auto id = fsidOf(sfxPath);
    ASSERT_NE(id, UNDEF);

    // Upload the file.
    ASSERT_TRUE(flushViaFileService(*client, sfxPath, timeout));

    auto handle = NodeHandle();
    ASSERT_TRUE(waitForFile(*client, "/x/s/sfx", handle, timeout));

    // The file's ID should not be derived from its handle.
    ASSERT_NE(id, handle.as8byte());

    // Listing or looking up the file while its inode is still in memory
    // shouldn't change its ID.
    ASSERT_TRUE(listed(sPath, "sfx"));
    EXPECT_EQ(fsidOf(sfxPath), id);

    // Purge the file's inode from memory.
    ASSERT_TRUE(purgeInodes(*client, mount, timeout));

    // Bring the file's inode back into memory.
    if (instantiateBy == INSTANTIATE_BY_READDIR)
        ASSERT_TRUE(listed(sPath, "sfx"));
    else
        EXPECT_EQ(fsidOf(sfxPath), id);

    // Reaching the file the other way shouldn't change its ID.
    ASSERT_TRUE(listed(sPath, "sfx"));

    EXPECT_EQ(fsidOf(sfxPath), id);

    auto described = client->describe(sfxPath);
    ASSERT_EQ(described.errorOr(API_OK), API_OK);
    EXPECT_EQ(described->mID.toU64(), id);

    // The file should be writable and removable.
    ASSERT_NO_FATAL_FAILURE(
        rewriteAndRemove(*client, mount, sPath, "sfx", "/x/s/sfx", id, timeout));

    // Clean up.
    ASSERT_TRUE(disableMounts(*client, mount, timeout));
    ASSERT_EQ(client->logout(false), API_OK);
}

TEST_F(FUSECommonTests, local_file_retains_id_after_upload_and_lookup)
{
    ASSERT_NO_FATAL_FAILURE(checkLocalFileRetainsID(INSTANTIATE_BY_LOOKUP, mDefaultTimeout));
}

TEST_F(FUSECommonTests, local_file_retains_id_after_upload_and_readdir)
{
    ASSERT_NO_FATAL_FAILURE(checkLocalFileRetainsID(INSTANTIATE_BY_READDIR, mDefaultTimeout));
}

TEST_F(FUSECommonTests, cloud_add)
{
    auto handle = ClientW()->makeDirectory("sdx", "/x/s");
    ASSERT_TRUE(handle);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return fs::is_directory(MountPathW() / "sdx", error) &&
                   fsidOf(MountPathW() / "sdx") == handle->as8byte();
        },
        mDefaultTimeout));

    EXPECT_TRUE(fs::is_directory(MountPathW() / "sdx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sdx"), handle->as8byte());
}

TEST_F(FUSECommonTests, cloud_add_replace)
{
    ASSERT_TRUE(makeFile(MountPathW() / "sfx", 32));

    auto handle = ClientW()->makeDirectory("sfx", "/x/s");
    ASSERT_TRUE(handle);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return fs::is_directory(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == handle->as8byte();
        },
        mDefaultTimeout));

    EXPECT_TRUE(fs::is_directory(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), handle->as8byte());
}

TEST_F(FUSECommonTests, cloud_move)
{
    auto id = fsidOf(MountPathW() / "sf0");
    ASSERT_NE(id, UNDEF);

    ASSERT_EQ(ClientW()->move("sf0", "/x/s/sf0", "/x/s/sd0"), API_OK);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathW() / "sf0", error) &&
                   fs::is_regular_file(MountPathW() / "sd0" / "sf0", error) &&
                   fsidOf(MountPathW() / "sd0" / "sf0") == id;
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathW() / "sf0", error));
    EXPECT_FALSE(error);
    EXPECT_TRUE(fs::is_regular_file(MountPathW() / "sd0" / "sf0", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sd0" / "sf0"), id);
}

TEST_F(FUSECommonTests, cloud_move_rename_replace)
{
    ASSERT_TRUE(makeFile(MountPathW() / "sfx", 32));

    auto info = ClientW()->get("/x/s/sd0/sd0d0");
    ASSERT_TRUE(info);

    ASSERT_EQ(ClientW()->move("sfx", "/x/s/sd0/sd0d0", "/x/s"), API_OK);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathW() / "sd0" / "sd0d0", error) &&
                   fs::is_directory(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == info->mHandle.as8byte();
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathW() / "sd0" / "sd0d0", error));
    EXPECT_FALSE(error);
    EXPECT_TRUE(fs::is_directory(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), info->mHandle.as8byte());
}

TEST_F(FUSECommonTests, cloud_move_replace)
{
    ASSERT_TRUE(makeFile(MountPathW() / "sfx", 32));

    auto info = ClientW()->get("/x/s/sd0");
    ASSERT_TRUE(info);

    ASSERT_EQ(ClientW()->move("sfx", "/x/s/sd0", "/x/s"), API_OK);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return fs::is_directory(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == info->mHandle.as8byte();
        },
        mDefaultTimeout));

    EXPECT_TRUE(fs::is_directory(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), info->mHandle.as8byte());
}

TEST_F(FUSECommonTests, cloud_remove)
{
    ASSERT_EQ(ClientW()->remove("/x/s/sf0"), API_OK);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            std::error_code error;
            return !fs::exists(MountPathW() / "sf0", error);
        },
        mDefaultTimeout));
}

TEST_F(FUSECommonTests, cloud_rename)
{
    auto info = ClientW()->get("/x/s/sf0");
    ASSERT_TRUE(info);

    ASSERT_EQ(ClientW()->move("sfx", "/x/s/sf0", "/x/s"), API_OK);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathW() / "sf0", error) &&
                   fs::exists(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == info->mHandle.as8byte();
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathW() / "sf0", error));
    EXPECT_FALSE(error);
    EXPECT_TRUE(fs::exists(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), info->mHandle.as8byte());
}

TEST_F(FUSECommonTests, cloud_rename_replace)
{
    ASSERT_TRUE(makeFile(MountPathW() / "sfx", 64));

    auto info = ClientW()->get("/x/s/sd0");
    ASSERT_TRUE(info);

    ASSERT_EQ(ClientW()->move("sfx", "/x/s/sd0", "/x/s"), API_OK);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathW() / "sd0", error) &&
                   fs::is_directory(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == info->mHandle.as8byte();
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
    EXPECT_TRUE(fs::is_directory(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), info->mHandle.as8byte());
}

TEST_F(FUSECommonTests, cloud_replace)
{
    ASSERT_TRUE(makeFile(MountPathW() / "sfx", 32));

    auto handle = ClientW()->makeDirectory("sfx", "/x/s");
    ASSERT_TRUE(handle);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return fs::is_directory(MountPathW() / "sfx", error) &&
                   fsidOf(MountPathW() / "sfx") == handle->as8byte();
        },
        mDefaultTimeout));

    EXPECT_TRUE(fs::is_directory(MountPathW() / "sfx", error));
    EXPECT_FALSE(error);
    EXPECT_EQ(fsidOf(MountPathW() / "sfx"), handle->as8byte());
}

TEST_F(FUSECommonTests, duplicate_names)
{
    // Add a few duplicate directories.
    ASSERT_EQ(ClientW()->makeDirectory("sd0", "/x/s").errorOr(API_OK), API_OK);
    ASSERT_EQ(ClientW()->makeDirectory("sd0", "/x/s").errorOr(API_OK), API_OK);

    // Sanity.
    auto names = ClientW()->childNames("/x/s");
    ASSERT_EQ(names.errorOr(API_OK), API_OK);
    EXPECT_EQ(names->count("sd0"), 0u);

    // Wait for the directory to become inaccessible.
    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathW() / "sd0", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
}

TEST_F(FUSECommonTests, file_cache_load)
{
    // Create a new client so not to interfere with later tests.
    auto client = CreateClient("filecache_" + randomName());
    ASSERT_TRUE(client);

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    auto handle = client->handle("/x/s");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Add a new mount.
    MountInfo mount;

    mount.mHandle = *handle;
    mount.name("s");
    mount.mFlags.mPersistent = true;
    mount.mPath = client->storagePath() / "s";

    UNIX_ONLY(ASSERT_TRUE(fs::create_directories(Path(mount.mPath))));

    ASSERT_EQ(client->addMount(mount), MOUNT_SUCCESS);

    // Enable the mount.
    ASSERT_EQ(client->enableMount(mount.name(), false), MOUNT_SUCCESS);

    // Create a new file.
    auto sfxData = randomBytes(32);
    auto sfxPath = client->storagePath() / "s" / "sfx";

    ASSERT_TRUE(makeFile(sfxPath, sfxData));

    // Modify an existing file.
    auto sf0Path = client->storagePath() / "s" / "sf0";

    ASSERT_TRUE(makeFile(sf0Path, 32));

    // Capture the file's ID.
    auto id = fsidOf(sfxPath);
    ASSERT_NE(id, UNDEF);

    // Disable the mount.
    auto observer = client->mountEventObserver();

    observer->expect({mount.name(), MOUNT_SUCCESS, MOUNT_DISABLED});

    ASSERT_EQ(client->disableMounts(false), MOUNT_SUCCESS);
    ASSERT_TRUE(observer->wait(mDefaultTimeout));

    // Log the client out and back in again (to prevent file upload.)
    {
        auto sessionToken = client->sessionToken();

        ASSERT_EQ(sessionToken.errorOr(API_OK), API_OK);

        ASSERT_EQ(client->logout(true), API_OK);
        ASSERT_EQ(client->login(*sessionToken), API_OK);
    }

    // Re-enable the mount.
    ASSERT_EQ(client->enableMount(mount.name(), false), MOUNT_SUCCESS);

    // Try and read the file's data back.
    ASSERT_EQ(readFile(sfxPath), sfxData);

    // Erase sf0.
    ASSERT_EQ(client->remove("/x/s/sf0"), API_OK);

    // Make sure we can't access sf0.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            std::error_code error;
            return !fs::exists(sf0Path, error) && !error;
        },
        mDefaultTimeout));

    // Disable the mount.
    observer->expect({mount.name(), MOUNT_SUCCESS, MOUNT_DISABLED});

    ASSERT_EQ(client->disableMounts(false), MOUNT_SUCCESS);
    ASSERT_TRUE(observer->wait(mDefaultTimeout));

    // Log out the client.
    ASSERT_EQ(client->logout(false), API_OK);
}

TEST_F(FUSECommonTests, modify_preserves_node_attributes)
{
    // Convenience.
    const auto path = MountPathW() / "sf0";

    // Get the handle of the file we're going to modify.
    auto before = ClientW()->handle("/x/s/sf0");
    ASSERT_EQ(before.errorOr(API_OK), API_OK);

    // Attributes that should survive a change to the file's content.
    const common::testing::Client::NodeAttributes attributes = {
        {"des", "description"},
        {"fav", "1"},
        {"lbl", "1"},
        {"sen", "1"},
        {"t", "tag"},
    };

    // Decorate the file with those attributes.
    ASSERT_EQ(ClientW()->setAttributes(*before, attributes), API_OK);

    // Modify the file's content via the mount.
    ASSERT_TRUE(makeFile(path, "sf0x"));

    // Wait for the modified content to be uploaded.
    //
    // We know this has happened when the file's handle changes.
    NodeHandle after;

    ASSERT_TRUE(waitFor(
        [&]()
        {
            auto handle = ClientW()->handle("/x/s/sf0");

            if (!handle || *handle == *before)
                return false;

            after = *handle;

            return true;
        },
        mDefaultTimeout));

    // Retrieve the attributes of the node that replaced our file.
    auto result = ClientW()->attributes(after);
    ASSERT_EQ(result.errorOr(API_OK), API_OK);

    // Make sure the node retains the attributes of the node it replaced.
    for (const auto& [name, value]: attributes)
    {
        auto i = result->find(name);

        ASSERT_NE(i, result->end()) << "Missing attribute: " << name;
        EXPECT_EQ(i->second, value) << "Unexpected value for attribute: " << name;
    }
}

TEST_F(FUSECommonTests, overlong_names)
{
    const auto name255 = std::string(MaxNameLength, 'a');
    const auto name256 = std::string(MaxNameLength + 1, 'b');

    // Create a directory to contain our children.
    const auto parent = randomName();

    ASSERT_EQ(ClientW()->makeDirectory(parent, "/x/s").errorOr(API_OK), API_OK);

    // Create children, witness last so we know when the others are visible.
    const auto parentPath = "/x/s/" + parent;

    for (const auto& name: {name255, name256, std::string("witness")})
        ASSERT_EQ(ClientW()->makeDirectory(name, parentPath).errorOr(API_OK), API_OK);

    std::error_code error;

    ASSERT_TRUE(waitFor(
        [&]()
        {
            return fs::exists(MountPathW() / parent / "witness", error);
        },
        mDefaultTimeout));

    // Overlong names are hidden, everything else is listed.
    std::set<std::string> names;

    for (const auto& entry: fs::directory_iterator(MountPathW() / parent))
        names.emplace(entry.path().filename().string());

    EXPECT_EQ(names, (std::set<std::string>{name255, "witness"}));
}

TEST_F(FUSECommonTests, reload)
{
    // Create a new client so not to interfere with future tests.
    auto client = CreateClient("reload_" + randomName());

    // Log the client in.
    ASSERT_EQ(client->login(1), API_OK);

    auto handle = client->handle("/x/s");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Add a new mount.
    MountInfo mount;

    mount.mHandle = *handle;
    mount.name("s");
    mount.mPath = client->storagePath() / "s";

    UNIX_ONLY(ASSERT_TRUE(fs::create_directories(Path(mount.mPath))));

    ASSERT_EQ(client->addMount(mount), MOUNT_SUCCESS);

    // Enable the mount.
    ASSERT_EQ(client->enableMount(mount.name(), false), MOUNT_SUCCESS);

    // Bring a few inodes into memory.

    // sd0 will be renamed to sdx.
    auto sd0i = fsidOf(client->storagePath() / "s" / "sd0");
    ASSERT_NE(sd0i, UNDEF);

    // sd1 will be removed.
    ASSERT_NE(fsidOf(client->storagePath() / "s" / "sd1"), UNDEF);

    // sd2 will be added.
    ASSERT_EQ(fsidOf(client->storagePath() / "s" / "sd2"), UNDEF);

    // sf0 will be moved to sdx/sf0.
    auto sf0i = fsidOf(client->storagePath() / "s" / "sf0");
    ASSERT_NE(sf0i, UNDEF);

    // sf2 will be added.
    ASSERT_EQ(fsidOf(client->storagePath() / "s" / "sf2"), UNDEF);

    // Tell FUSE to ignore node events.
    ASSERT_EQ(client->discard(true), MOUNT_SUCCESS);

    // Rename sd0 to sdx.
    ASSERT_EQ(client->move("sdx", "/x/s/sd0", "/x/s"), API_OK);

    // Remove sd1.
    ASSERT_EQ(client->remove("/x/s/sd1"), API_OK);

    // Add sd2.
    ASSERT_EQ(client->makeDirectory("sd2", "/x/s").errorOr(API_OK), API_OK);

    // Move sf0 to sdx/sf0.
    ASSERT_EQ(client->move("sf0", "/x/s/sf0", "/x/s/sdx"), API_OK);

    // Add sf2.
    {
        // Create a file to be uploaded.
        File sf2("sf2", "sf2", mScratchPath);

        // Upload the file.
        ASSERT_EQ(client->upload("/x/s", sf2.path()).errorOr(API_OK), API_OK);
    }

    // Simulate ETOOMANY by reloading the cloud tree.
    ASSERT_EQ(client->reload(), API_OK);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            // sd0 should no longer be visible.
            if (fsidOf(client->storagePath() / "s" / "sd0") != UNDEF)
                return false;

            // sd1 should no longer be visible.
            if (fsidOf(client->storagePath() / "s" / "sd1") != UNDEF)
                return false;

            // sd2 should be visible.
            if (fsidOf(client->storagePath() / "s" / "sd2") == UNDEF)
                return false;

            // sf0 should no longer be visible.
            if (fsidOf(client->storagePath() / "s" / "sf0") != UNDEF)
                return false;

            // sf2 should now be visible.
            if (fsidOf(client->storagePath() / "s" / "sf2") == UNDEF)
                return false;

            // sd0 should now be known as sdx.
            if (fsidOf(client->storagePath() / "s" / "sdx") != sd0i)
                return false;

            // sf0 should be visible under sdx.
            return fsidOf(client->storagePath() / "s" / "sdx" / "sf0") == sf0i;
        },
        mDefaultTimeout));

    EXPECT_EQ(fsidOf(client->storagePath() / "s" / "sd0"), UNDEF);
    EXPECT_EQ(fsidOf(client->storagePath() / "s" / "sd1"), UNDEF);
    EXPECT_NE(fsidOf(client->storagePath() / "s" / "sd2"), UNDEF);
    EXPECT_EQ(fsidOf(client->storagePath() / "s" / "sf0"), UNDEF);
    EXPECT_NE(fsidOf(client->storagePath() / "s" / "sf2"), UNDEF);
    EXPECT_EQ(fsidOf(client->storagePath() / "s" / "sdx"), sd0i);
    EXPECT_EQ(fsidOf(client->storagePath() / "s" / "sdx" / "sf0"), sf0i);
}

TEST_F(FUSECommonTests, share_changes_permissions)
{
    // Convenience.
    constexpr auto U_R =
        UNIX_OR_WINDOWS(fs::perms::owner_read, fs::perms::_File_attribute_readonly);

    UNIX_ONLY(constexpr auto U_W = fs::perms::owner_write);
    constexpr auto U_X = fs::perms::owner_exec;

    constexpr auto U_RW = UNIX_OR_WINDOWS(U_R | U_W, fs::perms::all);
    constexpr auto U_RWX = U_RW | U_X;
    constexpr auto U_RX = UNIX_OR_WINDOWS(U_R | U_X, U_RWX);

    // Conveniently queries a file's permissions.
    auto permissions = [](const Path& path) -> ErrorOr<fs::perms>
    {
        auto error = std::error_code();
        auto status = fs::status(path, error);

        if (!error)
            return status.permissions();

        return unexpected(API_EREAD);
    }; // permissions

    // Verify initial permissions are as we expect.
    auto perms = permissions(MountPathRS() / "sd0");
    ASSERT_EQ(perms.errorOr(API_OK), API_OK);
    EXPECT_EQ(perms.value(), U_RX);

    perms = permissions(MountPathRS() / "sf0");
    ASSERT_EQ(perms.errorOr(API_OK), API_OK);
    EXPECT_EQ(perms.value(), U_R);

    perms = permissions(MountPathWS() / "sd0");
    ASSERT_EQ(perms.errorOr(API_OK), API_OK);
    EXPECT_EQ(perms.value(), U_RWX);

    perms = permissions(MountPathWS() / "sf0");
    ASSERT_EQ(perms.errorOr(API_OK), API_OK);
    EXPECT_EQ(perms.value(), U_RW);

    // Change permissions of shares.
    {
        auto email = ClientS()->email();

        auto rs = ClientR()->handle("/x/s");
        ASSERT_EQ(rs.errorOr(API_OK), API_OK);

        auto ws = ClientW()->handle("/x/s");
        ASSERT_EQ(ws.errorOr(API_OK), API_OK);

        // Make read-only share writable.
        ASSERT_EQ(ClientR()->share(email, *rs, FULL), API_OK);

        // Make writalbe share read-only.
        ASSERT_EQ(ClientW()->share(email, *ws, RDONLY), API_OK);

        // Wait for sharee to recognize permission changes.
        ASSERT_TRUE(waitFor(
            [&]()
            {
                auto rs_ = ClientS()->get(*rs);
                auto ws_ = ClientS()->get(*ws);

                return (rs_ && rs_->mPermissions == FULL) && (ws_ && ws_->mPermissions == RDONLY);
            },
            mDefaultTimeout));
    }

    // Wait for mounts to recognize new permissions.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            auto perms = permissions(MountPathRS() / "sd0");

            if (!perms || *perms != U_RWX)
                return false;

            perms = permissions(MountPathRS() / "sf0");

            if (!perms || *perms != U_RW)
                return false;

            perms = permissions(MountPathWS() / "sd0");

            if (!perms || *perms != U_RX)
                return false;

            perms = permissions(MountPathWS() / "sf0");

            return perms && *perms == U_R;
        },
        mDefaultTimeout));
}

TEST_F(FUSECommonTests, supports_entities_with_international_names)
{
    static const std::string directoryName = "測試目錄";
    static const std::string fileName = "測試文件";

    // Convenience.
    auto sd0 = ClientW()->handle("x/s/sd0");
    ASSERT_EQ(sd0.errorOr(API_OK), API_OK);

    auto sd0f0 = ClientW()->handle("x/s/sd0/sd0f0");
    ASSERT_EQ(sd0f0.errorOr(API_OK), API_OK);

    // Give some cloud entities an internationalized name.
    ASSERT_EQ(ClientW()->move(fileName, "x/s/sd0/sd0f0", "x/s/sd0"), API_OK);
    ASSERT_EQ(ClientW()->move(directoryName, "x/s/sd0", "x/s"), API_OK);

    // Wait for our changes to be recognized by the SDK.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            auto info = ClientW()->get(*sd0);

            if (!info || info->mName != directoryName)
                return false;

            info = ClientW()->get(*sd0f0);

            return info && info->mName == fileName;
        },
        mDefaultTimeout));

    // Wait for our changes to be visible via our mount.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            // Convenience.
            auto dp = MountPathW() / directoryName;
            auto fp = dp / fileName;

            // Check for presence of directory and file.
            std::error_code error;

            return fs::is_directory(dp, error) && !error && fs::is_regular_file(fp, error) &&
                   !error;
        },
        mDefaultTimeout));

    // Make sure we can actually operate on these entities.
    ASSERT_EQ(readFile(MountPathW() / directoryName / fileName), "sd0f0");

    // Restore original names.
    std::error_code error;

    fs::rename(MountPathW() / directoryName / fileName,
               MountPathW() / directoryName / "sd0f0",
               error);

    ASSERT_FALSE(error);

    fs::rename(MountPathW() / directoryName, MountPathW() / "sd0", error);
    ASSERT_FALSE(error);

    // Wait for changes to be visible in the cloud.
    ASSERT_TRUE(waitFor(
        [&]()
        {
            return ClientW()->handle("x/s/sd0/sd0f0") == sd0f0 &&
                   ClientW()->handle("x/s/sd0") == sd0;
        },
        mDefaultTimeout));
}

} // testing
} // fuse
} // mega
