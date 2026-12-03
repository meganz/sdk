#include <mega/common/error_or.h>
#include <mega/common/node_info.h>
#include <mega/common/node_key_data.h>
#include <mega/common/platform/date_time.h>
#include <mega/common/platform/handle.h>
#include <mega/common/testing/cloud_path.h>
#include <mega/common/testing/directory.h>
#include <mega/common/testing/file.h>
#include <mega/common/testing/model.h>
#include <mega/common/testing/path.h>
#include <mega/common/testing/utility.h>
#include <mega/file_service/file.h>
#include <mega/file_service/file_id.h>
#include <mega/file_service/file_info.h>
#include <mega/file_service/file_range.h>
#include <mega/file_service/file_service.h>
#include <mega/file_service/file_service_result.h>
#include <mega/file_service/file_service_result_or.h>
#include <mega/file_service/file_verification.h>
#include <mega/fuse/common/constants.h>
#include <mega/fuse/common/inode_info.h>
#include <mega/fuse/common/mount_flags.h>
#include <mega/fuse/common/mount_result.h>
#include <mega/fuse/common/testing/client.h>
#include <mega/fuse/common/testing/utility.h>
#include <mega/fuse/platform/security_descriptor.h>
#include <mega/fuse/platform/security_identifier.h>
#include <mega/fuse/platform/testing/directory_monitor.h>
#include <mega/fuse/platform/testing/platform_tests.h>
#include <mega/fuse/platform/testing/printers.h>
#include <mega/fuse/platform/testing/wrappers.h>
#include <mega/fuse/platform/utility.h>

#include <aclapi.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <ios>
#include <iterator>
#include <malloc.h>
#include <memory>
#include <set>
#include <sstream>
#include <string>

namespace mega
{
namespace fuse
{
namespace testing
{

using common::DateTime;
using common::platform::Handle;
using common::testing::Directory;
using common::testing::Model;
using common::testing::randomBytes;
using common::testing::randomName;
using common::testing::waitFor;
using platform::fromWideString;
using platform::readOnlySecurityDescriptor;
using platform::readWriteSecurityDescriptor;
using platform::SecurityDescriptor;
using platform::SecurityIdentifier;

using namespace common;

union FileInfo
{
    BY_HANDLE_FILE_INFORMATION mByHandle;
    WIN32_FILE_ATTRIBUTE_DATA mByPath;
}; // FileInfo

// The rights a read-only inode grants the user, and nobody else.
constexpr ACCESS_MASK READ_ONLY_RIGHTS = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;

// Passed as rights where the mask follows the mount's mode rather than anything
// about the object under test, leaving only the "nobody but the user" property
// to check.
constexpr ACCESS_MASK ANY_RIGHTS = 0;

// Names that aren't valid UTF-16 and so can't be normalized.
//
// NTFS names are WTF-16 so a caller can hand the mount any of these. Each
// must be rejected as invalid rather than left to raise an exception that
// would unwind out of WinFSP's dispatch loop and take the mount down with it.
constexpr const wchar_t* MALFORMED_NAMES[] = {
    L"\xD800", // Lone high surrogate.
    L"\xDC00", // Lone low surrogate.
    L"\xDC00\xD800", // Reversed surrogate pair.
    L"sf0\xD800", // Lone high surrogate at the end.
    L"\xD800\xD800", // Two lone high surrogates.
    L"\xFFFE", // Noncharacter.
}; // MALFORMED_NAMES

// Describes descriptor in a form that's useful when an expectation below fails.
static std::string describe(const SecurityDescriptor& descriptor,
                            const SecurityIdentifier& identifier,
                            ACCESS_MASK rights)
{
    std::ostringstream ostream;

    ostream << "descriptor " << toString(descriptor) << ", expected " << toString(identifier);

    if (rights == ANY_RIGHTS)
        ostream << " to be the only trustee";
    else
        ostream << " to be granted " << std::hex << std::showbase << rights;

    return ostream.str();
}

// Succeeds if the descriptor is owned by identifier and its DACL is protected
// from inheritance and grants rights, and only rights, to identifier alone.
static ::testing::AssertionResult grantsAccessOnlyTo(const SecurityDescriptor& descriptor,
                                                     const SecurityIdentifier& identifier,
                                                     ACCESS_MASK rights)
{
    auto context = describe(descriptor, identifier, rights);

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;

    if (!GetSecurityDescriptorControl(descriptor.get(), &control, &revision))
        return ::testing::AssertionFailure() << "couldn't retrieve control flags: " << context;

    // An unprotected DACL can be widened again by an inherited ACE.
    if (!(control & SE_DACL_PROTECTED))
        return ::testing::AssertionFailure() << "DACL isn't protected: " << context;

    BOOL defaulted = FALSE;
    PSID owner = nullptr;

    if (!GetSecurityDescriptorOwner(descriptor.get(), &owner, &defaulted))
        return ::testing::AssertionFailure() << "couldn't retrieve owner: " << context;

    // Any other owner could rewrite the DACL at will.
    if (!owner || !EqualSid(owner, identifier.get()))
        return ::testing::AssertionFailure() << "owner isn't the user: " << context;

    BOOL present = FALSE;
    PACL dacl = nullptr;

    if (!GetSecurityDescriptorDacl(descriptor.get(), &present, &dacl, &defaulted))
        return ::testing::AssertionFailure() << "couldn't retrieve DACL: " << context;

    // A missing or NULL DACL grants everyone full access.
    if (!present || !dacl)
        return ::testing::AssertionFailure() << "DACL is absent or NULL: " << context;

    ACL_SIZE_INFORMATION info{};

    if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation))
        return ::testing::AssertionFailure() << "couldn't retrieve ACL information: " << context;

    // An empty DACL grants no one access.
    if (!info.AceCount)
        return ::testing::AssertionFailure() << "DACL is empty: " << context;

    ACCESS_MASK granted = 0;

    for (DWORD index = 0; index < info.AceCount; ++index)
    {
        LPVOID ace = nullptr;

        if (!GetAce(dacl, index, &ace))
            return ::testing::AssertionFailure()
                   << "couldn't retrieve ACE " << index << ": " << context;

        // Only access-allowed ACEs naming identifier are acceptable.
        if (static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE)
            return ::testing::AssertionFailure()
                   << "ACE " << index << " isn't an access-allowed ACE: " << context;

        if (!EqualSid(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart, identifier.get()))
            return ::testing::AssertionFailure()
                   << "ACE " << index << " names another trustee: " << context;

        granted |= static_cast<ACCESS_ALLOWED_ACE*>(ace)->Mask;
    }

    // A DACL granting the user nothing would make the mount unusable.
    if (!granted)
        return ::testing::AssertionFailure() << "DACL grants nothing: " << context;

    // And where the caller knows the mask, it must match exactly.
    if (rights != ANY_RIGHTS && granted != rights)
        return ::testing::AssertionFailure()
               << "DACL grants " << std::hex << std::showbase << granted << ": " << context;

    return ::testing::AssertionSuccess();
}

// Verifies that the security descriptor reported for path matches expected and
// that it grants rights to user and to no other trustee.
static void checkFileSecurity(const common::testing::Path& path,
                              const std::string& expected,
                              const SecurityIdentifier& user,
                              ACCESS_MASK rights)
{
    SCOPED_TRACE(path.string());

    auto computed = GetFileSecurityP(path);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    ASSERT_TRUE(computed);
    EXPECT_EQ(toString(computed), expected);
    EXPECT_TRUE(grantsAccessOnlyTo(computed, user, rights));
}

// Returns path's own security descriptor, without following the reparse point
// that makes a directory a mount point.
static SecurityDescriptor getMountPointSecurity(const common::testing::Path& path)
{
    auto handle = CreateFileP(path,
                              READ_CONTROL,
                              FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr,
                              OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                              Handle<>());

    if (!handle)
        return SecurityDescriptor();

    PSECURITY_DESCRIPTOR descriptor = nullptr;

    auto result = GetSecurityInfo(handle.get(),
                                  SE_FILE_OBJECT,
                                  DACL_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
                                      OWNER_SECURITY_INFORMATION,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  &descriptor);

    if (result != ERROR_SUCCESS)
        return SecurityDescriptor();

    return SecurityDescriptor(platform::LocalPtr<void>(descriptor));
}

// Returns an impersonation token that stands in for another, unprivileged,
// local account: it keeps this process's groups (Everyone, Users,
// Authenticated Users, the logon SID) but the user's own SID is deny-only, and
// every privilege but bypass traverse checking is removed. So the token can
// still reach the mount's paths, and would be let in by any ACE naming one of
// those groups, but never by an ACE naming the user.
static Handle<> otherUserToken()
{
    HANDLE process = nullptr;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &process))
        return Handle<>();

    Handle<> process_(process);

    auto user = SecurityIdentifier::user();

    // Administrators needn't be disabled: the tests aren't run elevated, so UAC
    // has already made it deny-only.
    SID_AND_ATTRIBUTES disabled[] = {{user.get(), 0}};

    HANDLE restricted = nullptr;

    if (!CreateRestrictedToken(process,
                               DISABLE_MAX_PRIVILEGE,
                               ARRAYSIZE(disabled),
                               disabled,
                               0,
                               nullptr,
                               0,
                               nullptr,
                               &restricted))
        return Handle<>();

    Handle<> restricted_(restricted);

    HANDLE impersonation = nullptr;

    if (!DuplicateToken(restricted, SecurityImpersonation, &impersonation))
        return Handle<>();

    return Handle<>(impersonation);
}

// Tries to open path with the desired access and returns the resulting error.
static DWORD tryOpen(const common::testing::Path& path, DWORD desired)
{
    auto handle = CreateFileP(path,
                              desired,
                              FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr,
                              OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS,
                              Handle<>());

    if (!handle)
        return static_cast<DWORD>(GetLastError());

    return ERROR_SUCCESS;
}

// Tries to open path with the desired access while impersonating token and
// returns the resulting error.
static DWORD tryOpenAs(const Handle<>& token, const common::testing::Path& path, DWORD desired)
{
    if (!SetThreadToken(nullptr, token.get()))
        return static_cast<DWORD>(GetLastError());

    auto result = tryOpen(path, desired);

    // Never leave the test thread running as someone else.
    if (!RevertToSelf())
        std::abort();

    return result;
}

// Upload a file to the writable mount's directory and wait for it to appear.
static common::ErrorOr<NodeHandle> uploadToMount(Client& client,
                                                 const std::string& name,
                                                 const std::string& content,
                                                 const common::testing::Path& mountPath)
{
    // Stage the content in a directory of our own: Client::upload(content, ...)
    // would stage it as <temp dir>/<name>, and CI runs several test processes
    // at once that would stage and delete the same file.
    common::testing::Directory directory(common::testing::randomName(), fs::temp_directory_path());
    common::testing::File file(content, name, directory.path());

    // Upload the file to the cloud.
    auto handle = client.upload(name, "/x/s", file.path());

    // Couldn't upload the file.
    if (!handle)
        return handle;

    // Wait for the file to appear in the mount.
    //
    // In share tests the file reaches the mount through the sharee's event
    // stream, which on CI has taken over 30 seconds.
    auto visible = waitFor(
        [&]()
        {
            std::error_code error;

            return fs::exists(mountPath / name, error);
        },
        std::chrono::minutes(1));

    // File never appeared in the mount.
    if (!visible)
        return common::unexpected(API_EINTERNAL);

    // Return the file's handle to our caller.
    return handle;
}

// Put the specified mount in integrity mode.
//
// In share tests the read-write mount is hosted by the sharee (ClientWS) and
// is named "Sw"; in standard tests it is hosted by the owner and named "sw".
static MountResult enableIntegrityMode(Client& client, const std::string& name)
{
    // Retrieve the mount's current flags.
    auto flags = client.mountFlags(name);

    // Couldn't retrieve the mount's flags.
    if (!flags)
        return MOUNT_UNKNOWN;

    // Enable integrity mode.
    flags->mIntegrityMode = true;

    // Update the mount's flags.
    return client.mountFlags(name, *flags);
}

// Open a file managed by the File Service so its state can be inspected.
static file_service::FileServiceResultOr<file_service::File> serviceFile(Client& client,
                                                                         NodeHandle handle)
{
    return client.fileService().open(file_service::FileID::from(handle));
}

// A page-aligned buffer, as required by unbuffered file I/O.
using AlignedBuffer = std::unique_ptr<char, decltype(&_aligned_free)>;

static AlignedBuffer alignedBuffer(std::size_t size)
{
    return AlignedBuffer(static_cast<char*>(_aligned_malloc(size, 4096)), &_aligned_free);
}

// Size of the files used by the integrity mode tests.
constexpr std::uint64_t SCENARIO_FILE_SIZE = 512u << 10;

// How much data the integrity mode tests transfer in a single call.
//
// Unbuffered I/O requires offsets and lengths that are multiples of the
// volume's sector size and a page-aligned buffer.
constexpr DWORD INTEGRITY_IO_SIZE = 4096;

// Open a file on the writable mount for unbuffered I/O.
//
// Without FILE_FLAG_NO_BUFFERING the cache manager would answer repeated
// reads itself and complete writes before the lazy writer ever reached the
// file system, which would break assertions made right after each call.
static Handle<> openUnbuffered(const common::testing::Path& path,
                               DWORD desiredAccess,
                               DWORD creationDisposition = OPEN_EXISTING)
{
    return CreateFileP(path,
                       desiredAccess,
                       FILE_SHARE_READ,
                       nullptr,
                       creationDisposition,
                       FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
                       Handle<>());
}

TEST_P(FUSEPlatformTests, create_directory_fails_when_below_file)
{
    EXPECT_FALSE(CreateDirectoryP(MountPathW() / "sf0" / "sdx", nullptr));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, create_directory_fails_when_read_only)
{
    EXPECT_FALSE(CreateDirectoryP(MountPathR() / "sdx", nullptr));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_FALSE(fs::exists(MountPathR() / "sdx", error));
}

TEST_P(FUSEPlatformTests, create_directory_fails_when_unknown)
{
    EXPECT_FALSE(CreateDirectoryP(MountPathW() / "sdx" / "sdy", nullptr));
    EXPECT_EQ(GetLastError(), ERROR_PATH_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, create_directory_succeeds)
{
    EXPECT_TRUE(CreateDirectoryP(MountPathW() / "sdx", nullptr));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            // Make sure the new directory's visible in the cloud.
            auto info = ClientW()->get("/x/s/sdx");

            // Directory isn't in the cloud.
            if (!info)
                return false;

            // Wrong name or type.
            if (info->mName != "sdx" || !info->mIsDirectory)
                return false;

            std::error_code error;

            // Make sure the new directory is visible under observer.
            return fs::is_directory(MountPathO() / "sdx", error) && !error;
        },
        mDefaultTimeout));
}

TEST_P(FUSEPlatformTests, create_file_fails_when_below_file)
{
    EXPECT_FALSE(CreateFileP(MountPathW() / "sf0" / "sfy",
                             GENERIC_WRITE,
                             0,
                             nullptr,
                             CREATE_NEW,
                             0,
                             Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, create_file_fails_when_read_only)
{
    EXPECT_FALSE(
        CreateFileP(MountPathR() / "sfx", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);
}

TEST_P(FUSEPlatformTests, create_file_fails_when_unknown)
{
    EXPECT_FALSE(CreateFileP(MountPathW() / "sdx" / "sfx",
                             GENERIC_WRITE,
                             0,
                             nullptr,
                             CREATE_NEW,
                             0,
                             Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_PATH_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, create_file_succeeds)
{
    auto handle =
        CreateFileP(MountPathW() / "sfx", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    FileInfo fileInfo;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &fileInfo.mByHandle));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeLow);
    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeHigh);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileAttributesExP(MountPathO() / "sfx",
                                        GetFileExInfoStandard,
                                        &fileInfo.mByPath) &&
                   GetLastError() == ERROR_SUCCESS && !fileInfo.mByPath.nFileSizeLow &&
                   !fileInfo.mByPath.nFileSizeHigh;
        },
        mDefaultTimeout));

    EXPECT_TRUE(
        GetFileAttributesExP(MountPathO() / "sfx", GetFileExInfoStandard, &fileInfo.mByPath));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_FALSE(fileInfo.mByPath.nFileSizeLow);
    EXPECT_FALSE(fileInfo.mByPath.nFileSizeHigh);

    EXPECT_TRUE(FlushFileBuffers(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    handle.reset();

    EXPECT_TRUE(waitFor(
        [&]()
        {
            auto info = ClientW()->get("/x/s/sfx");

            return info && !info->mIsDirectory && !info->mSize;
        },
        mDefaultTimeout));

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, delete_file_fails_when_below_file)
{
    EXPECT_FALSE(DeleteFileP(MountPathW() / "sf0" / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, delete_file_fails_when_directory)
{
    EXPECT_FALSE(DeleteFileP(MountPathW() / "sd0"));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, delete_file_fails_when_read_only)
{
    EXPECT_FALSE(DeleteFileP(MountPathR() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathR() / "sf0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, delete_file_fails_when_unknown)
{
    EXPECT_FALSE(DeleteFileP(MountPathW() / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, delete_file_succeeds)
{
    EXPECT_TRUE(DeleteFileP(MountPathW() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sf0") && !fs::exists(MountPathO() / "sf0", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sf0"));
    EXPECT_FALSE(fs::exists(MountPathO() / "sf0"));
}

TEST_P(FUSEPlatformTests, find_files_skips_overlong_names)
{
    // Names are measured in UTF-16 units: each of these characters needs two.
    const std::string character = "\xF0\x9F\x98\x80";

    std::string name255;
    std::string name256;

    for (auto i = 0u; i < MaxNameLength / 2; ++i)
        name255 += character;

    name256 = name255 + character;
    name255 += "a";

    // Long enough that the size of its directory entry overflows a UINT16.
    const auto nameWrap =
        std::string((0x10000 - sizeof(FSP_FSCTL_DIR_INFO)) / sizeof(wchar_t), 'c');

    // Create a directory to contain our children.
    const auto parent = randomName();

    ASSERT_EQ(ClientW()->makeDirectory(parent, "/x/s").errorOr(API_OK), API_OK);

    // Create children, witness last so we know when the others are visible.
    const auto parentPath = "/x/s/" + parent;

    for (const auto& name: {name255, name256, nameWrap, std::string("witness")})
        ASSERT_EQ(ClientW()->makeDirectory(name, parentPath).errorOr(API_OK), API_OK);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            std::error_code error;

            return fs::exists(MountPathW() / parent / "witness", error);
        },
        mDefaultTimeout));

    // Enumerate the directory's entries.
    std::set<std::string> names;

    auto info = WIN32_FIND_DATAW();
    auto handle = FindFirstFileP(MountPathW() / parent / "*", &info);

    ASSERT_TRUE(handle);

    for (auto more = true; more; more = FindNextFileW(handle.get(), &info) != FALSE)
        names.emplace(fromWideString(info.cFileName));

    EXPECT_EQ(GetLastError(), ERROR_NO_MORE_FILES);

    // Overlong names are skipped, everything else is listed.
    EXPECT_EQ(names, (std::set<std::string>{".", "..", name255, "witness"}));
}

TEST_P(FUSEPlatformTests, find_first_file_fails_when_no_match)
{
    auto info = WIN32_FIND_DATAW();
    auto handle = FindFirstFileP(MountPathW() / "x*", &info);
    EXPECT_FALSE(handle);
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, find_first_file_succeeds_when_singular)
{
    auto sf0 = ClientW()->get("/x/s/sf0");
    ASSERT_TRUE(sf0);

    auto info = WIN32_FIND_DATAW();
    auto handle = FindFirstFileP(MountPathW() / "sf0", &info);
    EXPECT_TRUE(handle);
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    auto& info_ = reinterpret_cast<WIN32_FILE_ATTRIBUTE_DATA&>(info);
    EXPECT_EQ(info_, *sf0);
}

TEST_P(FUSEPlatformTests, find_first_file_succeeds)
{
    std::map<std::string, NodeInfo> expectations;

    {
        auto s = ClientW()->get("/x/s");
        ASSERT_EQ(s.errorOr(API_OK), API_OK);

        expectations[".."] = *s;

        auto sd0 = ClientW()->get("/x/s/sd0");
        ASSERT_EQ(sd0.errorOr(API_OK), API_OK);

        expectations["."] = *sd0;

        auto names = ClientW()->childNames(sd0->mHandle);
        ASSERT_EQ(names.errorOr(API_OK), API_OK);

        for (const auto& name: *names)
        {
            auto child = ClientW()->get(sd0->mHandle, name);
            ASSERT_TRUE(child);

            expectations[child->mName] = *child;
        }

        ASSERT_GT(expectations.size(), 2u);
    }

    auto info = WIN32_FIND_DATAW();
    auto handle = FindFirstFileP(MountPathW() / "sd0" / "*", &info);

    EXPECT_TRUE(handle);

    while (GetLastError() == ERROR_SUCCESS)
    {
        auto name = fromWideString(info.cFileName);
        EXPECT_FALSE(name.empty());

        if (name.empty())
            continue;

        auto i = expectations.find(name);
        EXPECT_NE(i, expectations.end()) << "Couldn't locate directory entry for: " << name;

        if (i == expectations.end())
            continue;

        auto& attributes = reinterpret_cast<WIN32_FILE_ATTRIBUTE_DATA&>(info);
        ASSERT_EQ(attributes, i->second);

        if (attributes != i->second)
            continue;

        expectations.erase(i);

        FindNextFileW(handle.get(), &info);
    }

    EXPECT_EQ(GetLastError(), ERROR_NO_MORE_FILES);
    EXPECT_TRUE(expectations.empty());
}

TEST_P(FUSEPlatformTests, get_file_attributes_fails_when_below_file)
{
    auto buffer = WIN32_FILE_ATTRIBUTE_DATA();

    EXPECT_FALSE(
        GetFileAttributesExP(MountPathW() / "sf0" / "sdx", GetFileExInfoStandard, &buffer));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, get_file_attributes_fails_when_unknown)
{
    auto buffer = WIN32_FILE_ATTRIBUTE_DATA();

    EXPECT_FALSE(GetFileAttributesExP(MountPathW() / "sdx", GetFileExInfoStandard, &buffer));
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, get_file_attributes_succeeds)
{
    auto buffer = WIN32_FILE_ATTRIBUTE_DATA();
    auto info = ClientRS()->describe(MountPathR() / "sd0");

    ASSERT_TRUE(info);
    EXPECT_TRUE(GetFileAttributesExP(MountPathR() / "sd0", GetFileExInfoStandard, &buffer));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(buffer, *info);

    info = ClientWS()->describe(MountPathW() / "sf0");

    ASSERT_TRUE(info);
    EXPECT_TRUE(GetFileAttributesExP(MountPathW() / "sf0", GetFileExInfoStandard, &buffer));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(buffer, *info);

    info = ClientRS()->describe(MountPathR() / "sf0");

    ASSERT_TRUE(info);
    EXPECT_TRUE(GetFileAttributesExP(MountPathR() / "sf0", GetFileExInfoStandard, &buffer));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(buffer, *info);
}

TEST_P(FUSEPlatformTests, get_file_security_fails_when_below_file)
{
    EXPECT_FALSE(GetFileSecurityP(MountPathW() / "sf0" / "x"));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, get_file_security_fails_when_unknown)
{
    EXPECT_FALSE(GetFileSecurityP(MountPathW() / "x"));
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, get_file_security_succeeds)
{
    // Mounted content is the user's decrypted cloud data so every DACL must
    // name the user and no other trustee. The expected rights are spelled out
    // here rather than taken from the descriptors under test: comparing those
    // against themselves wouldn't notice a builder that started handing out
    // access to someone else.
    auto user = SecurityIdentifier::user();
    ASSERT_TRUE(user);

    auto expected = toString(platform::readOnlySecurityDescriptor());

    checkFileSecurity(MountPathR() / "sd0", expected, user, READ_ONLY_RIGHTS);
    checkFileSecurity(MountPathR() / "sf0", expected, user, READ_ONLY_RIGHTS);

    expected = toString(platform::readWriteSecurityDescriptor());

    checkFileSecurity(MountPathW() / "sd0", expected, user, FILE_ALL_ACCESS);
    checkFileSecurity(MountPathW() / "sf0", expected, user, FILE_ALL_ACCESS);
}

TEST_P(FUSEPlatformTests, get_file_security_fails_when_name_malformed)
{
    // Querying a name's security is answered by Dispatcher::getSecurityByName,
    // which WinFSP calls before it performs any access check: this is
    // reachable by any local account, not just the mount's owner, and so must
    // never throw.
    for (std::size_t i = 0; i < std::size(MALFORMED_NAMES); ++i)
    {
        SCOPED_TRACE("name " + std::to_string(i));

        auto path = MountPathW() / common::testing::Path(std::filesystem::path(MALFORMED_NAMES[i]));

        EXPECT_FALSE(GetFileSecurityP(path));
        EXPECT_EQ(GetLastError(), ERROR_INVALID_NAME);
    }

    // And the mount's still serving requests.
    EXPECT_TRUE(GetFileSecurityP(MountPathW() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, get_mount_point_security_grants_access_only_to_user)
{
    // The mount point and the volume root are handed the same descriptors as
    // the inodes below them. Leaving either traversable would expose the mount
    // to every local account regardless of how the files themselves are
    // scoped, and neither is covered by get_file_security_succeeds.
    //
    // Both are selected by Mount::writable(), not by the permissions of what
    // they expose, and MountPathR() isn't read-only at the mount level in every
    // suite: under the shared parameters it is deliberately a read-write mount
    // of a read-only share. So the mask isn't a property of the path here, and
    // only the trustee is worth pinning; get_file_security_succeeds covers the
    // masks on the inodes below.
    auto user = SecurityIdentifier::user();
    ASSERT_TRUE(user);

    // The mount points themselves, as WinFSP created them on the local
    // filesystem.
    {
        SCOPED_TRACE("read-only mount point");

        auto computed = getMountPointSecurity(MountPathR());
        ASSERT_TRUE(computed);
        EXPECT_TRUE(grantsAccessOnlyTo(computed, user, ANY_RIGHTS));
    }

    {
        SCOPED_TRACE("read-write mount point");

        auto computed = getMountPointSecurity(MountPathW());
        ASSERT_TRUE(computed);
        EXPECT_TRUE(grantsAccessOnlyTo(computed, user, FILE_ALL_ACCESS));
    }

    // And the volume roots, reached by following those mount points.
    {
        SCOPED_TRACE("read-only volume root");

        auto computed = GetFileSecurityP(MountPathR());
        ASSERT_TRUE(computed);
        EXPECT_TRUE(grantsAccessOnlyTo(computed, user, ANY_RIGHTS));
    }

    {
        SCOPED_TRACE("read-write volume root");

        auto computed = GetFileSecurityP(MountPathW());
        ASSERT_TRUE(computed);
        EXPECT_TRUE(grantsAccessOnlyTo(computed, user, FILE_ALL_ACCESS));
    }
}

TEST_P(FUSEPlatformTests, get_volume_information_succeeds)
{
    auto info = GetVolumeInformationByPath(MountPathW());
    EXPECT_TRUE(info);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    if (HasFailure())
        return;

    EXPECT_EQ(info->mFilesystemName, "WinFsp");

    using ::testing::StrCaseEq;

    EXPECT_THAT(info->mVolumeName, StrCaseEq("s"));
}

TEST_P(FUSEPlatformTests, integrity_off_read)
{
    // Convenience.
    using file_service::FileVerification;

    // Upload a file.
    auto content = randomBytes(2u << 20);
    auto handle = uploadToMount(*ClientW(), "sfu", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Read a small piece of the file.
    auto sfu = openUnbuffered(MountPathW() / "sfu", GENERIC_READ);
    ASSERT_TRUE(sfu);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    ASSERT_EQ(SetFilePointer(sfu.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfu.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(0, numRead));

    // Content read outside integrity mode is never verified.
    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_P(FUSEPlatformTests, integrity_off_read_executable_name)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Upload a file whose name suggests it's an executable.
    auto content = randomBytes(2u << 20);
    auto handle = uploadToMount(*ClientW(), "tool.exe", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Read a small piece of the file through a mount not in integrity mode.
    //
    // Antivirus software may open and read the file as well: those reads
    // are harmless as they're subject to the same verification.
    auto tool = openUnbuffered(MountPathW() / "tool.exe", GENERIC_READ);
    ASSERT_TRUE(tool);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    ASSERT_EQ(SetFilePointer(tool.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(tool.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(0, numRead));

    // Executables are always fetched and verified before being read.
    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, content.size())));
    EXPECT_EQ(file->info().verification(), FileVerification::VERIFIED);
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_read)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file large enough that a small read wouldn't otherwise fetch it all.
    auto content = randomBytes(2u << 20);
    auto handle = uploadToMount(*ClientW(), "sfv", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Read a small piece of the file.
    auto sfv = openUnbuffered(MountPathW() / "sfv", GENERIC_READ);
    ASSERT_TRUE(sfv);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    ASSERT_EQ(SetFilePointer(sfv.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfv.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(0, numRead));

    // The whole file should have been fetched and verified before the read.
    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, content.size())));
    EXPECT_EQ(file->info().verification(), FileVerification::VERIFIED);
    EXPECT_FALSE(file->info().dirty());
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_write)
{
    // Convenience.
    using file_service::FileRange;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(2u << 20);
    auto handle = uploadToMount(*ClientW(), "sfw", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Overwrite the start of the file.
    auto sfw = openUnbuffered(MountPathW() / "sfw", GENERIC_WRITE);
    ASSERT_TRUE(sfw);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numWritten = 0u;

    std::transform(content.begin(),
                   content.begin() + INTEGRITY_IO_SIZE,
                   buffer.get(),
                   [](char byte)
                   {
                       return static_cast<char>(~byte);
                   });

    ASSERT_EQ(SetFilePointer(sfw.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(WriteFile(sfw.get(), buffer.get(), INTEGRITY_IO_SIZE, &numWritten, nullptr));
    ASSERT_EQ(numWritten, INTEGRITY_IO_SIZE);

    // The whole file must have been fetched before the write landed.
    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, content.size())));
    EXPECT_TRUE(file->info().dirty());
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_append)
{
    // Convenience.
    using file_service::FileRange;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfa", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    // Append a block to the file.
    //
    // FILE_APPEND_DATA without FILE_WRITE_DATA makes every write an append.
    //
    // The kernel refuses FILE_APPEND_DATA together with FILE_FLAG_NO_BUFFERING
    // (ERROR_INVALID_PARAMETER) so the handle has to be buffered. Write-through
    // makes the cache manager hand the write to the file system, as a write to
    // the end of the file, before WriteFile returns, which keeps the
    // assertions below valid.
    auto sfa = CreateFileP(MountPathW() / "sfa",
                           GENERIC_READ | FILE_APPEND_DATA,
                           FILE_SHARE_READ,
                           nullptr,
                           OPEN_EXISTING,
                           FILE_FLAG_WRITE_THROUGH,
                           Handle<>());
    ASSERT_TRUE(sfa);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numWritten = 0u;

    std::memset(buffer.get(), 'x', INTEGRITY_IO_SIZE);

    ASSERT_TRUE(WriteFile(sfa.get(), buffer.get(), INTEGRITY_IO_SIZE, &numWritten, nullptr));
    ASSERT_EQ(numWritten, INTEGRITY_IO_SIZE);

    // The whole file must have been fetched before the append landed.
    constexpr auto newSize = SCENARIO_FILE_SIZE + INTEGRITY_IO_SIZE;

    EXPECT_EQ(file->info().size(), newSize);
    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, newSize)));
    EXPECT_TRUE(file->info().dirty());
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_truncate)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfc2", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfc2 = openUnbuffered(MountPathW() / "sfc2", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfc2);

    // Clean, unverified: a truncate to a non-zero size fetches and verifies
    // the whole file first, which is why the retained prefix is entirely cached.
    //
    // SetEndOfFile reaches the file system via Mount::setFileSize.
    constexpr auto newSize = static_cast<DWORD>(SCENARIO_FILE_SIZE / 2);

    ASSERT_EQ(SetFilePointer(sfc2.get(), newSize, nullptr, FILE_BEGIN), newSize);
    ASSERT_TRUE(SetEndOfFile(sfc2.get()));

    EXPECT_EQ(file->info().size(), SCENARIO_FILE_SIZE / 2);
    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE / 2)));
    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_truncate_to_zero)
{
    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(2u << 20);
    auto handle = uploadToMount(*ClientW(), "sft", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Truncate the file to zero by opening it with TRUNCATE_EXISTING.
    //
    // The truncate reaches the file system via Mount::overwrite.
    auto sft = openUnbuffered(MountPathW() / "sft", GENERIC_WRITE, TRUNCATE_EXISTING);
    ASSERT_TRUE(sft);

    // Replacing the content entirely needs nothing fetched beforehand.
    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_TRUE(file->ranges().empty());
    EXPECT_EQ(file->info().size(), 0u);
    EXPECT_TRUE(file->info().dirty());
}

TEST_P(FUSEPlatformTests, integrity_clean_unverified_touch)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfm", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfm = openUnbuffered(MountPathW() / "sfm", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfm);

    // Clean, unverified: changing the modification time fetches and verifies
    // the whole file first, so a failed verification surfaces here rather
    // than going unnoticed when the file is flushed.
    const auto when = std::chrono::system_clock::now() + std::chrono::minutes(5);
    const FILETIME written = DateTime(when);

    ASSERT_TRUE(SetFileTime(sfm.get(), nullptr, nullptr, &written));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE)));
    EXPECT_EQ(file->info().modified(), std::chrono::system_clock::to_time_t(when));
    EXPECT_TRUE(file->info().dirty());
}

TEST_P(FUSEPlatformTests, integrity_verified_write)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfc1", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfc1 = openUnbuffered(MountPathW() / "sfc1", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfc1);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numTransferred = 0u;

    // Clean, unverified: a read fetches and verifies the whole file first.
    ASSERT_EQ(SetFilePointer(sfc1.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfc1.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numTransferred), content.substr(0, numTransferred));

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE)));
    EXPECT_EQ(file->info().verification(), FileVerification::VERIFIED);
    EXPECT_FALSE(file->info().dirty());

    // Verified: a write proceeds directly and invalidates the verification.
    std::transform(content.begin(),
                   content.begin() + INTEGRITY_IO_SIZE,
                   buffer.get(),
                   [](char byte)
                   {
                       return static_cast<char>(~byte);
                   });

    ASSERT_EQ(SetFilePointer(sfc1.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(WriteFile(sfc1.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);

    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
    EXPECT_EQ(file->info().size(), SCENARIO_FILE_SIZE);
}

TEST_P(FUSEPlatformTests, integrity_verified_read_and_truncate)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfc3", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfc3 = openUnbuffered(MountPathW() / "sfc3", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfc3);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    // Verify the file by reading it.
    ASSERT_EQ(SetFilePointer(sfc3.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfc3.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Verified: a read is served from disk and leaves the state alone.
    ASSERT_EQ(SetFilePointer(sfc3.get(), INTEGRITY_IO_SIZE, nullptr, FILE_BEGIN),
              INTEGRITY_IO_SIZE);
    ASSERT_TRUE(ReadFile(sfc3.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(INTEGRITY_IO_SIZE, numRead));

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE)));
    EXPECT_EQ(file->info().verification(), FileVerification::VERIFIED);
    EXPECT_FALSE(file->info().dirty());

    // Verified: a truncate to a non-zero size proceeds directly and
    // invalidates the verification.
    constexpr auto newSize = static_cast<DWORD>(SCENARIO_FILE_SIZE / 2);

    ASSERT_EQ(SetFilePointer(sfc3.get(), newSize, nullptr, FILE_BEGIN), newSize);
    ASSERT_TRUE(SetEndOfFile(sfc3.get()));

    EXPECT_EQ(file->info().size(), SCENARIO_FILE_SIZE / 2);
    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE / 2)));
    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_P(FUSEPlatformTests, integrity_verified_truncate_to_zero)
{
    // Convenience.
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfc4", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfc4 = openUnbuffered(MountPathW() / "sfc4", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfc4);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    // Verify the file by reading it.
    ASSERT_EQ(SetFilePointer(sfc4.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfc4.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(file->info().verification(), FileVerification::VERIFIED);

    // Verified: a truncate to zero proceeds directly.
    ASSERT_EQ(SetFilePointer(sfc4.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(SetEndOfFile(sfc4.get()));

    EXPECT_EQ(file->info().size(), 0u);
    EXPECT_TRUE(file->ranges().empty());
    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
}

TEST_P(FUSEPlatformTests, integrity_dirty_unverified_is_served_as_is)
{
    // Convenience.
    using file_service::FileVerification;

    // Upload a file.
    //
    // What the cache contains is not asserted in this test. On Windows a
    // filter driver reads the head and tail of a file through our handle as
    // soon as it's opened for writing (seen on CI: 32 KiB at offset 0 and at
    // the end), and a read at offset 0 makes the File Service download the
    // file to its end, so the cache is whole before the test has done
    // anything. The POSIX twin of this test covers "no fetch"; here we only
    // check that a dirty file is served without ever being verified.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sfc5", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    auto sfc5 = openUnbuffered(MountPathW() / "sfc5", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfc5);

    // Blocks written before and after entering integrity mode.
    constexpr DWORD offset0 = 0;
    constexpr DWORD offset1 = 2 * INTEGRITY_IO_SIZE;

    auto block0 = alignedBuffer(INTEGRITY_IO_SIZE);
    auto block1 = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numTransferred = 0u;

    auto invert = [](char byte)
    {
        return static_cast<char>(~byte);
    };

    std::transform(content.begin() + offset0,
                   content.begin() + offset0 + INTEGRITY_IO_SIZE,
                   block0.get(),
                   invert);

    std::transform(content.begin() + offset1,
                   content.begin() + offset1 + INTEGRITY_IO_SIZE,
                   block1.get(),
                   invert);

    // Dirty the file before entering integrity mode: nothing has been
    // fetched or verified.
    ASSERT_EQ(SetFilePointer(sfc5.get(), offset0, nullptr, FILE_BEGIN), offset0);
    ASSERT_TRUE(WriteFile(sfc5.get(), block0.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);

    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Dirty, unverified: a write proceeds directly and the file stays unverified.
    ASSERT_EQ(SetFilePointer(sfc5.get(), offset1, nullptr, FILE_BEGIN), offset1);
    ASSERT_TRUE(WriteFile(sfc5.get(), block1.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);

    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Dirty, unverified: a truncate to a non-zero size proceeds directly.
    constexpr auto newSize = static_cast<DWORD>(SCENARIO_FILE_SIZE / 2);

    ASSERT_EQ(SetFilePointer(sfc5.get(), newSize, nullptr, FILE_BEGIN), newSize);
    ASSERT_TRUE(SetEndOfFile(sfc5.get()));

    EXPECT_EQ(file->info().size(), newSize);
    EXPECT_TRUE(file->info().dirty());
    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Dirty, unverified: a read is served as is, without verification.
    //
    // Read the gap between the two written blocks so the read can't be
    // satisfied by what the writes cached.
    constexpr DWORD gap = INTEGRITY_IO_SIZE;

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);

    ASSERT_EQ(SetFilePointer(sfc5.get(), gap, nullptr, FILE_BEGIN), gap);
    ASSERT_TRUE(ReadFile(sfc5.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numTransferred), content.substr(gap, numTransferred));

    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Dirty, unverified: a truncate to zero proceeds directly.
    ASSERT_EQ(SetFilePointer(sfc5.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(SetEndOfFile(sfc5.get()));

    EXPECT_EQ(file->info().size(), 0u);
    EXPECT_TRUE(file->ranges().empty());
}

TEST_P(FUSEPlatformTests, integrity_empty_file)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // Empty: unlike libfuse, WinFsp hands a read at the end of an empty file
    // to the file system, so the read verifies the file trivially (there is
    // no content to hash) and returns no data.
    auto handle0 = uploadToMount(*ClientW(), "sfe0", std::string(), MountPathW());
    ASSERT_EQ(handle0.errorOr(API_OK), API_OK);

    auto file0 = serviceFile(*ClientWS(), *handle0);
    ASSERT_EQ(file0.errorOr(file_service::FILE_SERVICE_SUCCESS),
              file_service::FILE_SERVICE_SUCCESS);

    auto sfe0 = openUnbuffered(MountPathW() / "sfe0", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfe0);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numTransferred = 0u;

    ASSERT_EQ(SetFilePointer(sfe0.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sfe0.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, 0u);

    EXPECT_EQ(file0->info().verification(), FileVerification::VERIFIED);
    EXPECT_EQ(file0->info().size(), 0u);

    // Verified: a write proceeds directly, dirtying the file and
    // invalidating the verification.
    std::memset(buffer.get(), 'x', INTEGRITY_IO_SIZE);

    ASSERT_EQ(SetFilePointer(sfe0.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(WriteFile(sfe0.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(numTransferred, INTEGRITY_IO_SIZE);

    EXPECT_EQ(file0->info().size(), INTEGRITY_IO_SIZE);
    EXPECT_TRUE(file0->info().dirty());
    EXPECT_EQ(file0->info().verification(), FileVerification::UNVERIFIED);

    // Empty: a truncate to a non-zero size grows the file directly.
    auto handle1 = uploadToMount(*ClientW(), "sfe1", std::string(), MountPathW());
    ASSERT_EQ(handle1.errorOr(API_OK), API_OK);

    auto file1 = serviceFile(*ClientWS(), *handle1);
    ASSERT_EQ(file1.errorOr(file_service::FILE_SERVICE_SUCCESS),
              file_service::FILE_SERVICE_SUCCESS);

    auto sfe1 = openUnbuffered(MountPathW() / "sfe1", GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfe1);

    ASSERT_EQ(SetFilePointer(sfe1.get(), INTEGRITY_IO_SIZE, nullptr, FILE_BEGIN),
              INTEGRITY_IO_SIZE);
    ASSERT_TRUE(SetEndOfFile(sfe1.get()));

    EXPECT_EQ(file1->info().size(), INTEGRITY_IO_SIZE);
    EXPECT_THAT(file1->ranges(), ::testing::ElementsAre(FileRange(0, INTEGRITY_IO_SIZE)));
    EXPECT_TRUE(file1->info().dirty());

    // And back to zero.
    ASSERT_EQ(SetFilePointer(sfe1.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(SetEndOfFile(sfe1.get()));

    EXPECT_EQ(file1->info().size(), 0u);
    EXPECT_TRUE(file1->ranges().empty());
}

TEST_P(FUSEPlatformTests, integrity_mac_mismatch_fails)
{
    // Convenience.
    using file_service::FileVerification;

    // Upload the file outside the mounted tree: once a node is visible in a
    // mount, FUSE holds a cloud-sourced description of it and the service
    // would no longer take the registration below into account.
    const auto name = randomName();

    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = ClientW()->upload(content, name, "/x");
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    // Retrieve the file's key data.
    auto keyData = ClientW()->keyData(*handle, false);
    ASSERT_EQ(keyData.errorOr(API_OK), API_OK);

    // Corrupt the MAC stored in the key without disturbing the key or IV.
    auto corrupted = *keyData;

    ASSERT_EQ(corrupted.mKeyAndIV.size(), static_cast<std::size_t>(FILENODEKEYLENGTH));

    corrupted.mKeyAndIV[8] ^= 0x01;
    corrupted.mKeyAndIV[24] ^= 0x01;

    // Register the file with the mount's service using the corrupted key.
    auto id = ClientWS()->fileService().add(*handle, corrupted, content.size());
    ASSERT_EQ(id.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    // Now move the file into the mounted tree and wait for it to appear.
    ASSERT_EQ(ClientW()->move(name, "/x/" + name, "/x/s"), API_OK);

    ASSERT_TRUE(waitFor(
        [&]()
        {
            std::error_code error;

            return fs::exists(MountPathW() / name, error);
        },
        mDefaultTimeout));

    // Put the writable mount in integrity mode.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    auto sfm = openUnbuffered(MountPathW() / name, GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(sfm);

    // Verification fails so the file can't be read.
    //
    // The mount reports the failure as STATUS_UNSUCCESSFUL, which Win32
    // surfaces as ERROR_GEN_FAILURE.
    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numTransferred = 0u;

    ASSERT_EQ(SetFilePointer(sfm.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_FALSE(ReadFile(sfm.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(GetLastError(), ERROR_GEN_FAILURE);

    // Nor written.
    std::memset(buffer.get(), 'x', INTEGRITY_IO_SIZE);

    ASSERT_EQ(SetFilePointer(sfm.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_FALSE(WriteFile(sfm.get(), buffer.get(), INTEGRITY_IO_SIZE, &numTransferred, nullptr));
    ASSERT_EQ(GetLastError(), ERROR_GEN_FAILURE);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);
    EXPECT_FALSE(file->info().dirty());

    // The content that failed verification has been discarded.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            return file->ranges().empty();
        },
        mDefaultTimeout));
}

TEST_P(FUSEPlatformTests, integrity_toggle_applies_to_open_handle)
{
    // Convenience.
    using file_service::FileRange;
    using file_service::FileVerification;

    // Upload a file.
    auto content = randomBytes(SCENARIO_FILE_SIZE);
    auto handle = uploadToMount(*ClientW(), "sft", content, MountPathW());
    ASSERT_EQ(handle.errorOr(API_OK), API_OK);

    auto file = serviceFile(*ClientWS(), *handle);
    ASSERT_EQ(file.errorOr(file_service::FILE_SERVICE_SUCCESS), file_service::FILE_SERVICE_SUCCESS);

    // Open the file before the mount enters integrity mode.
    auto sft = openUnbuffered(MountPathW() / "sft", GENERIC_READ);
    ASSERT_TRUE(sft);

    auto buffer = alignedBuffer(INTEGRITY_IO_SIZE);
    DWORD numRead = 0u;

    ASSERT_EQ(SetFilePointer(sft.get(), 0, nullptr, FILE_BEGIN), 0u);
    ASSERT_TRUE(ReadFile(sft.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(0, numRead));

    EXPECT_EQ(file->info().verification(), FileVerification::UNVERIFIED);

    // Enter integrity mode while the file is still open.
    ASSERT_EQ(enableIntegrityMode(*ClientWS(), isShareTest() ? "Sw" : "sw"), MOUNT_SUCCESS);

    // The next read on the same handle fetches and verifies the file.
    //
    // Read from the far end of the file so that nothing already fetched
    // could satisfy the read on its own.
    constexpr auto offset = static_cast<DWORD>(SCENARIO_FILE_SIZE - INTEGRITY_IO_SIZE);

    ASSERT_EQ(SetFilePointer(sft.get(), offset, nullptr, FILE_BEGIN), offset);
    ASSERT_TRUE(ReadFile(sft.get(), buffer.get(), INTEGRITY_IO_SIZE, &numRead, nullptr));
    ASSERT_EQ(numRead, INTEGRITY_IO_SIZE);
    ASSERT_EQ(std::string(buffer.get(), numRead), content.substr(offset, numRead));

    EXPECT_THAT(file->ranges(), ::testing::ElementsAre(FileRange(0, SCENARIO_FILE_SIZE)));
    EXPECT_EQ(file->info().verification(), FileVerification::VERIFIED);
}

TEST_P(FUSEPlatformTests, move_fails_when_below_file)
{
    EXPECT_FALSE(MoveFileExP(MountPathW() / "sd0", MountPathW() / "sf0" / "sd0", 0));

    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);

    EXPECT_FALSE(MoveFileExP(MountPathW() / "sf0" / "sd0", MountPathW() / "sd0", 0));

    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, move_fails_when_read_only)
{
    EXPECT_FALSE(MoveFileExP(MountPathR() / "sf0", MountPathR() / "sd0" / "sf0", 0));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathR() / "sf0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, move_fails_when_target_exists)
{
    EXPECT_FALSE(MoveFileExP(MountPathW() / "sf0", MountPathW() / "sf1", 0));

    EXPECT_EQ(GetLastError(), ERROR_ALREADY_EXISTS);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sf0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, move_fails_when_unknown)
{
    EXPECT_FALSE(MoveFileExP(MountPathW() / "sfx", MountPathW() / "sd0" / "sfx", 0));

    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, move_move_succeeds)
{
    BY_HANDLE_FILE_INFORMATION before;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sd0", before));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sd0", MountPathW() / "sd1" / "sd0", 0));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION after;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sd1" / "sd0", after));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sd0/sd0d0") && ClientW()->get("/x/s/sd1/sd0/sd0d0") &&
                   !fs::exists(MountPathO() / "sd0" / "sd0d0", error) &&
                   fs::exists(MountPathO() / "sd1" / "sd0" / "sd0d0", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sd0/sd0d0"));
    EXPECT_TRUE(ClientW()->get("/x/s/sd1/sd0/sd0d0"));
    EXPECT_FALSE(fs::exists(MountPathO() / "sd0" / "sd0d0", error));
    EXPECT_TRUE(fs::exists(MountPathO() / "sd1" / "sd0" / "sd0d0", error));
}

TEST_P(FUSEPlatformTests, move_rename_succeeds)
{
    BY_HANDLE_FILE_INFORMATION before;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sf0", before));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sf0", MountPathW() / "sfx", 0));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION after;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sfx", after));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sf0") && ClientW()->get("/x/s/sfx") &&
                   !fs::exists(MountPathO() / "sf0", error) &&
                   fs::exists(MountPathO() / "sfx", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sf0"));
    EXPECT_TRUE(ClientW()->get("/x/s/sfx"));
    EXPECT_FALSE(fs::exists(MountPathO() / "sf0", error));
    EXPECT_TRUE(fs::exists(MountPathO() / "sfx", error));
}

TEST_P(FUSEPlatformTests, move_fails_when_name_malformed)
{
    // The target of a move is a name the caller supplies that no earlier
    // callback has seen: Dispatcher::rename normalizes it for itself.
    for (std::size_t i = 0; i < std::size(MALFORMED_NAMES); ++i)
    {
        SCOPED_TRACE("name " + std::to_string(i));

        auto target =
            MountPathW() / common::testing::Path(std::filesystem::path(MALFORMED_NAMES[i]));

        EXPECT_FALSE(MoveFileExP(MountPathW() / "sf0", target, 0));
        EXPECT_EQ(GetLastError(), ERROR_INVALID_NAME);
    }

    // The source is untouched and the mount's still serving requests.
    //
    // GetFileAttributesW(...) doesn't reset the last error on success so it
    // must be cleared here, or we'd read the error left by the last move.
    SetLastError(ERROR_SUCCESS);

    EXPECT_NE(GetFileAttributesP(MountPathW() / "sf0"), INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, move_replace_directory_fails)
{
    EXPECT_FALSE(MoveFileExP(MountPathW() / "sd0",
                             MountPathW() / "sd1" / "sd1d0",
                             MOVEFILE_REPLACE_EXISTING));

    EXPECT_EQ(GetLastError(), ERROR_ALREADY_EXISTS);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, move_replace_file_fails_when_target_is_directory)
{
    EXPECT_FALSE(MoveFileExP(MountPathW() / "sf0",
                             MountPathW() / "sd0" / "sd0d0",
                             MOVEFILE_REPLACE_EXISTING));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sf0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, move_replace_file_cloud_local_succeeds)
{
    BY_HANDLE_FILE_INFORMATION sf0o;
    BY_HANDLE_FILE_INFORMATION sf0w;

    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sf0", sf0o));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sf0", sf0w));
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sfx", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sf0", MountPathW() / "sfx", MOVEFILE_REPLACE_EXISTING));

    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_FALSE(fs::exists(MountPathW() / "sf0", error));

    BY_HANDLE_FILE_INFORMATION sfx;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sfx", sfx));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sf0w, sfx);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sf0") && ClientW()->get("/x/s/sfx") &&
                   !fs::exists(MountPathO() / "sf0", error) &&
                   GetFileInformationByPath(MountPathO() / "sfx", sfx) &&
                   GetLastError() == ERROR_SUCCESS && sf0o == sfx;
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sf0"));
    EXPECT_TRUE(ClientW()->get("/x/s/sfx"));
    EXPECT_FALSE(fs::exists(MountPathO() / "sf0", error));
    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sfx", sfx));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sf0o, sfx);
}

TEST_P(FUSEPlatformTests, move_replace_file_local_local_succeeds)
{
    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sfx", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sfy", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION sfxo;
    BY_HANDLE_FILE_INFORMATION sfxw;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sfx", sfxw));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileInformationByPath(MountPathO() / "sfx", sfxo) &&
                   GetLastError() == ERROR_SUCCESS;
        },
        mDefaultTimeout));

    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sfx", sfxo));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sfx", MountPathW() / "sfy", MOVEFILE_REPLACE_EXISTING));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_FALSE(fs::exists(MountPathW() / "sfx", error));

    BY_HANDLE_FILE_INFORMATION sfy;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sfy", sfy));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sfxw, sfy);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathO() / "sfx", error) &&
                   GetFileInformationByPath(MountPathO() / "sfy", sfy) && sfxo == sfy;
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathO() / "sfx", error));
    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sfy", sfy));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sfxo, sfy);

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sfy"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, move_replace_file_local_cloud_succeeds)
{
    // Quick hack to make sure the cloud is regenerated.
    ASSERT_EQ(ClientW()->remove("/x/s/sf1"), API_OK);

    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sfx", GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION sfxo;
    BY_HANDLE_FILE_INFORMATION sfxw;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sfx", sfxw));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileInformationByPath(MountPathO() / "sfx", sfxo);
        },
        mDefaultTimeout));

    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sfx", sfxo));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sfx", MountPathW() / "sf0", MOVEFILE_REPLACE_EXISTING));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_FALSE(fs::exists(MountPathW() / "sfx", error));

    BY_HANDLE_FILE_INFORMATION sf0;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sf0", sf0));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sfxw, sf0);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !fs::exists(MountPathO() / "sfx", error) &&
                   GetFileInformationByPath(MountPathO() / "sf0", sf0) && sfxo == sf0;
        },
        mDefaultTimeout));

    EXPECT_FALSE(fs::exists(MountPathO() / "sfx", error));
    EXPECT_TRUE(GetFileInformationByPath(MountPathO() / "sf0", sf0));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(sfxo, sf0);

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, move_replace_file_succeeds)
{
    BY_HANDLE_FILE_INFORMATION before;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sf0", before));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(MoveFileExP(MountPathW() / "sf0", MountPathW() / "sf1", MOVEFILE_REPLACE_EXISTING));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION after;

    EXPECT_TRUE(GetFileInformationByPath(MountPathW() / "sf1", after));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sf0") && ClientW()->get("/x/s/sf1") &&
                   !fs::exists(MountPathO() / "sf0", error) &&
                   fs::exists(MountPathO() / "sf1", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sf0"));
    EXPECT_TRUE(ClientW()->get("/x/s/sf1"));
    EXPECT_FALSE(fs::exists(MountPathO() / "sf0", error));
    EXPECT_TRUE(fs::exists(MountPathO() / "sf1", error));
}

TEST_P(FUSEPlatformTests, open_file_fails_when_below_file)
{
    EXPECT_FALSE(CreateFileP(MountPathR() / "sf0" / "sfx",
                             GENERIC_READ,
                             0,
                             nullptr,
                             OPEN_EXISTING,
                             0,
                             Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, open_file_fails_when_unknown)
{
    EXPECT_FALSE(
        CreateFileP(MountPathR() / "sfx", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, open_file_succeeds)
{
    // Should be able to open a directory.
    EXPECT_TRUE(CreateFileP(MountPathR() / "sd0",
                            GENERIC_READ,
                            0,
                            nullptr,
                            OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS,
                            Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // Should be able to open a file for reading.
    EXPECT_TRUE(
        CreateFileP(MountPathR() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // Should be able to open a file for reading and writing.
    EXPECT_TRUE(CreateFileP(MountPathW() / "sf0",
                            GENERIC_READ | GENERIC_WRITE,
                            0,
                            nullptr,
                            OPEN_EXISTING,
                            0,
                            Handle<>()));

    // Should be able to open a file for writing.
    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sf0", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // Should be able to open a file for appending.
    EXPECT_TRUE(CreateFileP(MountPathW() / "sf0",
                            FILE_APPEND_DATA,
                            0,
                            nullptr,
                            OPEN_EXISTING,
                            0,
                            Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, open_file_fails_when_name_malformed)
{
    // Opening and creating both pass through Dispatcher::getSecurityByName
    // and then Dispatcher::open or Dispatcher::create, each of which
    // normalizes the name for itself.
    for (std::size_t i = 0; i < std::size(MALFORMED_NAMES); ++i)
    {
        SCOPED_TRACE("name " + std::to_string(i));

        auto path = MountPathW() / common::testing::Path(std::filesystem::path(MALFORMED_NAMES[i]));

        EXPECT_FALSE(CreateFileP(path, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>()));
        EXPECT_EQ(GetLastError(), ERROR_INVALID_NAME);

        // Nor can a file with such a name be created.
        EXPECT_FALSE(CreateFileP(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, Handle<>()));
        EXPECT_EQ(GetLastError(), ERROR_INVALID_NAME);
    }

    // And the mount's still serving requests.
    EXPECT_TRUE(
        CreateFileP(MountPathW() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, open_file_truncate_fails_when_read_only)
{
    EXPECT_FALSE(CreateFileP(MountPathR() / "sf0",
                             GENERIC_READ | GENERIC_WRITE,
                             0,
                             nullptr,
                             TRUNCATE_EXISTING,
                             0,
                             Handle<>()));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);
}

TEST_P(FUSEPlatformTests, open_file_truncate_succeeds)
{
    auto handle = CreateFileP(MountPathW() / "sf0",
                              GENERIC_WRITE,
                              0,
                              nullptr,
                              TRUNCATE_EXISTING,
                              0,
                              Handle<>());

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    ASSERT_TRUE(handle);

    FileInfo fileInfo;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &fileInfo.mByHandle));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeLow);
    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeHigh);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileAttributesExP(MountPathO() / "sf0",
                                        GetFileExInfoStandard,
                                        &fileInfo.mByPath) &&
                   GetLastError() == ERROR_SUCCESS && !fileInfo.mByPath.nFileSizeLow &&
                   !fileInfo.mByPath.nFileSizeHigh;
        },
        mDefaultTimeout));

    EXPECT_TRUE(
        GetFileAttributesExP(MountPathO() / "sf0", GetFileExInfoStandard, &fileInfo.mByPath));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_FALSE(fileInfo.mByPath.nFileSizeLow);
    EXPECT_FALSE(fileInfo.mByPath.nFileSizeHigh);

    EXPECT_TRUE(FlushFileBuffers(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            auto info = ClientW()->get("/x/s/sf0");
            return info && !info->mSize;
        },
        mDefaultTimeout));

    auto info = ClientW()->get("/x/s/sf0");

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mSize, 0);
}

TEST_P(FUSEPlatformTests, other_user_is_denied_access)
{
    // The descriptor tests above check what the DACLs say. This checks what
    // WinFSP does with them: another local account must not be able to open
    // anything in the mount, while the user still can.
    auto token = otherUserToken();
    ASSERT_TRUE(token) << "couldn't create token: " << GetLastError();

    struct Case
    {
        common::testing::Path mPath;
        DWORD mDesired;
    }; // Case

    const Case cases[] = {
        {MountPathR(), FILE_LIST_DIRECTORY},
        {MountPathR() / "sd0", FILE_LIST_DIRECTORY},
        {MountPathR() / "sf0", FILE_READ_DATA},
        {MountPathW(), FILE_LIST_DIRECTORY},
        {MountPathW() / "sd0", FILE_LIST_DIRECTORY},
        {MountPathW() / "sf0", FILE_READ_DATA},
        {MountPathW() / "sf0", FILE_WRITE_DATA},
    };

    for (const auto& c: cases)
    {
        SCOPED_TRACE(c.mPath.string());

        // The user can open the path.
        EXPECT_EQ(tryOpen(c.mPath, c.mDesired), static_cast<DWORD>(ERROR_SUCCESS));

        // Anyone else is turned away by the path's own DACL, rather than
        // failing to find it.
        EXPECT_EQ(tryOpenAs(token, c.mPath, c.mDesired), static_cast<DWORD>(ERROR_ACCESS_DENIED));
    }
}

TEST_P(FUSEPlatformTests, read_directory_changes_succeeds)
{
    Directory directory(randomName(), mScratchPath);

    {
        Model model;

        model.generate("x/s", 2, 2, 2);
        model.populate(directory.path());
    }

    DirectoryMonitor monitor(directory.path());
}

TEST_P(FUSEPlatformTests, read_fails_when_write_only)
{
    auto handle =
        CreateFileP(MountPathW() / "sf0", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    char buffer;

    EXPECT_FALSE(ReadFile(handle.get(), &buffer, sizeof(buffer), nullptr, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);
}

TEST_P(FUSEPlatformTests, read_succeeds)
{
    auto handle =
        CreateFileP(MountPathR() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_TRUE(handle);

    std::string buffer(32, '\x0');
    DWORD numRead = 0u;

    EXPECT_TRUE(
        ReadFile(handle.get(), &buffer[0], static_cast<DWORD>(buffer.size()), &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    buffer.resize(numRead);

    EXPECT_EQ(buffer, "sf0");
}

TEST_P(FUSEPlatformTests, read_write_succeeds)
{
    constexpr auto BYTES_PER_THREAD = 4u;
    constexpr auto NUM_ITERATIONS = 128u;
    constexpr auto NUM_THREADS = 4u;

    std::atomic<bool> terminate{false};

    auto loop = [&](std::size_t index)
    {
        auto handle = CreateFileP(MountPathW() / "sfx",
                                  GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr,
                                  OPEN_ALWAYS,
                                  0,
                                  Handle<>());

        if (!handle)
            return terminate.store(true);

        auto offset = static_cast<DWORD>(BYTES_PER_THREAD * index);

        for (auto i = 0u; !terminate && i < NUM_ITERATIONS; ++i)
        {
            if (SetFilePointer(handle.get(), offset, nullptr, FILE_BEGIN) != offset)
                return terminate.store(true);

            auto written = randomBytes(BYTES_PER_THREAD);
            auto numWritten = 0ul;

            if (!WriteFile(handle.get(), &written[0], BYTES_PER_THREAD, &numWritten, nullptr))
                return terminate.store(true);

            if (numWritten != BYTES_PER_THREAD)
                return terminate.store(true);

            if (SetFilePointer(handle.get(), offset, nullptr, FILE_BEGIN) != offset)
                return terminate.store(true);

            auto read = std::string(BYTES_PER_THREAD, '\x0');
            auto numRead = 0ul;

            if (!ReadFile(handle.get(), &read[0], BYTES_PER_THREAD, &numRead, nullptr))
                return terminate.store(true);

            if (numRead != BYTES_PER_THREAD || read != written)
                return terminate.store(true);
        }
    }; // loop

    std::vector<std::thread> threads;

    for (auto i = 0u; i < NUM_THREADS; ++i)
        threads.emplace_back(std::thread(std::bind(loop, i)));

    while (!threads.empty())
    {
        threads.back().join();
        threads.pop_back();
    }

    EXPECT_FALSE(terminate);

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, remove_directory_fails_when_below_file)
{
    EXPECT_FALSE(RemoveDirectoryP(MountPathW() / "sf0" / "sdx"));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, remove_directory_fails_when_file)
{
    EXPECT_FALSE(RemoveDirectoryP(MountPathW() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, remove_directory_fails_when_not_empty)
{
    EXPECT_FALSE(RemoveDirectoryP(MountPathW() / "sd0"));
    EXPECT_EQ(GetLastError(), ERROR_DIR_NOT_EMPTY);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sd0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, remove_directory_fails_when_read_only)
{
    EXPECT_FALSE(RemoveDirectoryP(MountPathR() / "sd0" / "sd0d0"));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    std::error_code error;

    EXPECT_TRUE(fs::exists(MountPathW() / "sd0" / "sd0d0", error));
    EXPECT_FALSE(error);
}

TEST_P(FUSEPlatformTests, remove_directory_fails_when_unknown)
{
    EXPECT_FALSE(RemoveDirectoryP(MountPathW() / "sdx"));
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, remove_directory_succeeds)
{
    EXPECT_TRUE(RemoveDirectoryP(MountPathW() / "sd0" / "sd0d0"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return !ClientW()->get("/x/s/sd0/sd0d0") &&
                   !fs::exists(MountPathW() / "sd0" / "sd0d0", error);
        },
        mDefaultTimeout));

    EXPECT_FALSE(ClientW()->get("/x/s/sd0/sd0d0"));
    EXPECT_FALSE(fs::exists(MountPathW() / "sd0" / "sd0d0", error));
}

// Extending a file's allocation size must never extend the file itself.
//
// Windows extends a file's allocation size, rounded up to the volume's
// allocation unit, before it writes any data to that file. Were we to honor
// those requests, the file would be padded with zeroes which we would then
// upload to the cloud as if the application had written them.
TEST_P(FUSEPlatformTests, set_allocation_size_doesnt_extend_file_succeeds)
{
    auto handle = CreateFileP(MountPathW() / "sfx",
                              GENERIC_READ | GENERIC_WRITE,
                              0,
                              nullptr,
                              CREATE_NEW,
                              0,
                              Handle<>());

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    ASSERT_TRUE(handle);

    // Write a little content to our file.
    auto written = randomBytes(3);
    auto numWritten = 0ul;

    EXPECT_TRUE(WriteFile(handle.get(),
                          &written[0],
                          static_cast<DWORD>(written.size()),
                          &numWritten,
                          nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numWritten, static_cast<DWORD>(written.size()));

    // Extend the file's allocation size as Windows would.
    FILE_ALLOCATION_INFO allocationInfo{};

    allocationInfo.AllocationSize.QuadPart = 64 * 1024;

    EXPECT_TRUE(SetFileInformationByHandle(handle.get(),
                                           FileAllocationInfo,
                                           &allocationInfo,
                                           sizeof(allocationInfo)));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // The file's size must not have changed.
    FileInfo fileInfo;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &fileInfo.mByHandle));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(fileInfo.mByHandle.nFileSizeLow, static_cast<DWORD>(written.size()));
    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeHigh);

    // Flush our changes to the cloud.
    EXPECT_TRUE(FlushFileBuffers(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // Only the content we wrote should've been uploaded.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            auto info = ClientW()->get("/x/s/sfx");

            return info && info->mSize == static_cast<m_off_t>(written.size());
        },
        mDefaultTimeout));

    auto info = ClientW()->get("/x/s/sfx");

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mSize, static_cast<m_off_t>(written.size()));

    handle.reset();

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, set_attributes_fails_when_unsupported_attributes_changed)
{
    auto before = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_NE(before, INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(SetFileAttributesP(MountPathW() / "sf0", FILE_ATTRIBUTE_OFFLINE));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    SetLastError(ERROR_SUCCESS);

    auto after = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_attributes_on_folder)
{
    auto before = GetFileAttributesP(MountPathW() / "sd0");
    EXPECT_NE(before, INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(
        SetFileAttributesP(MountPathW() / "sd0", FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetFileAttributesP(MountPathW() / "sd0", FILE_ATTRIBUTE_NORMAL));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(SetFileAttributesP(MountPathW() / "sd0", FILE_ATTRIBUTE_OFFLINE));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    SetLastError(ERROR_SUCCESS);

    auto after = GetFileAttributesP(MountPathW() / "sd0");
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_attributes_succeeds_but_attributes_not_changed)
{
    auto before = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_NE(before, INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetFileAttributesP(MountPathW() / "sf0", FILE_ATTRIBUTE_READONLY));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetFileAttributesP(MountPathW() / "sf0", FILE_ATTRIBUTE_HIDDEN));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(
        SetFileAttributesP(MountPathW() / "sf0", FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetFileAttributesP(MountPathW() / "sf0", FILE_ATTRIBUTE_NORMAL));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_attributes_fails_when_read_only)
{
    auto before = GetFileAttributesP(MountPathR() / "sf0");
    EXPECT_NE(before, INVALID_FILE_ATTRIBUTES);
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(SetFileAttributesP(MountPathR() / "sf0", before));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    SetLastError(ERROR_SUCCESS);

    auto after = GetFileAttributesP(MountPathR() / "sf0");
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_attributes_succeeds)
{
    auto before = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_NE(before, INVALID_FILE_ATTRIBUTES);
    ASSERT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetFileAttributesP(MountPathW() / "sf0", before));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = GetFileAttributesP(MountPathW() / "sf0");
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_security_fails_when_below_file)
{
    auto descriptor = readOnlySecurityDescriptor();

    EXPECT_FALSE(SetFileSecurityP(MountPathW() / "sf0" / "x", descriptor));
    EXPECT_EQ(GetLastError(), ERROR_DIRECTORY);
}

TEST_P(FUSEPlatformTests, set_file_security_fails_when_changed)
{
    auto before = GetFileSecurityP(MountPathW() / "sf0");
    EXPECT_TRUE(before);

    auto after = readOnlySecurityDescriptor();

    EXPECT_FALSE(SetFileSecurityP(MountPathW() / "sf0", after));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    after = GetFileSecurityP(MountPathW() / "sf0");
    EXPECT_TRUE(after);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_security_fails_when_read_only)
{
    auto before = GetFileSecurityP(MountPathR() / "sf0");
    EXPECT_TRUE(before);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = readWriteSecurityDescriptor();

    EXPECT_FALSE(SetFileSecurityP(MountPathR() / "sf0", after));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    after = GetFileSecurityP(MountPathR() / "sf0");
    EXPECT_TRUE(after);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_security_fails_when_unknown)
{
    auto descriptor = readWriteSecurityDescriptor();

    EXPECT_FALSE(SetFileSecurityP(MountPathW() / "sfx", descriptor));
    EXPECT_EQ(GetLastError(), ERROR_FILE_NOT_FOUND);
}

TEST_P(FUSEPlatformTests, set_file_security_succeeds)
{
    auto before = GetFileSecurityP(MountPathW() / "sf0");
    EXPECT_TRUE(before);

    EXPECT_TRUE(SetFileSecurityP(MountPathW() / "sf0", before));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = GetFileSecurityP(MountPathW() / "sf0");
    EXPECT_TRUE(after);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_time_fails_when_changing_creation_time)
{
    auto handle = CreateFileP(MountPathW() / "sf0",
                              GENERIC_READ | GENERIC_WRITE,
                              0,
                              nullptr,
                              OPEN_EXISTING,
                              0,
                              Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    FileTimes before;

    EXPECT_TRUE(GetFileTime(handle.get(), &before.mCreated, &before.mAccessed, &before.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = before;
    auto next = std::chrono::system_clock::now() + std::chrono::minutes(5);

    after.mCreated = DateTime(next);

    EXPECT_FALSE(SetFileTime(handle.get(), &after.mCreated, &after.mAccessed, &after.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    SetLastError(ERROR_SUCCESS);

    EXPECT_TRUE(GetFileTime(handle.get(), &after.mCreated, &after.mAccessed, &after.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_time_fails_when_read_only)
{
    auto handle =
        CreateFileP(MountPathR() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    FileTimes before;

    EXPECT_TRUE(GetFileTime(handle.get(), &before.mCreated, &before.mAccessed, &before.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto after = before;
    auto next = std::chrono::system_clock::now() + std::chrono::minutes(5);

    after.mWritten = DateTime(next);

    EXPECT_FALSE(SetFileTime(handle.get(), &after.mCreated, &after.mAccessed, &after.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    SetLastError(ERROR_SUCCESS);

    EXPECT_TRUE(GetFileTime(handle.get(), &after.mCreated, &after.mAccessed, &after.mWritten));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(after, before);
}

TEST_P(FUSEPlatformTests, set_file_time_succeeds)
{
    auto handle = CreateFileP(MountPathW() / "sf0",
                              GENERIC_READ | GENERIC_WRITE,
                              0,
                              nullptr,
                              OPEN_EXISTING,
                              0,
                              Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    BY_HANDLE_FILE_INFORMATION expected;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &expected));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto next = std::chrono::system_clock::now() + std::chrono::minutes(5);

    expected.ftCreationTime = DateTime(next);
    expected.ftLastAccessTime = DateTime(next);
    expected.ftLastWriteTime = DateTime(next);

    EXPECT_TRUE(SetFileTime(handle.get(), nullptr, nullptr, &expected.ftLastWriteTime));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    FileInfo computed;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &computed.mByHandle));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(computed.mByHandle, expected);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileAttributesExP(MountPathO() / "sf0",
                                        GetFileExInfoStandard,
                                        &computed.mByPath) &&
                   GetLastError() == ERROR_SUCCESS && computed.mByPath == expected;
        },
        mDefaultTimeout));

    EXPECT_TRUE(
        GetFileAttributesExP(MountPathO() / "sf0", GetFileExInfoStandard, &computed.mByPath));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(computed.mByPath, expected);

    // Flush our changes to the cloud.
    EXPECT_TRUE(FlushFileBuffers(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    // Convenience.
    using common::ErrorOr;
    using common::NodeInfo;

    ErrorOr<NodeInfo> info;

    // Make sure the file's new modification time is visible in the cloud.
    EXPECT_TRUE(waitFor(
        [&]()
        {
            info = ClientW()->get("/x/s/sf0");
            return info && DateTime(info->mModified) == next;
        },
        mDefaultTimeout));

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    EXPECT_EQ(DateTime(info->mModified), next);
}

TEST_P(FUSEPlatformTests, truncate_fails_when_read_only)
{
    auto sf0 = ClientW()->get("/x/s/sf0");
    ASSERT_TRUE(sf0);

    sf0->mPermissions = RDONLY;

    auto handle =
        CreateFileP(MountPathR() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    ASSERT_TRUE(handle);

    EXPECT_FALSE(SetFilePointer(handle.get(), 0, nullptr, FILE_BEGIN));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_FALSE(SetEndOfFile(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);

    WIN32_FILE_ATTRIBUTE_DATA info;

    SetLastError(ERROR_SUCCESS);

    EXPECT_TRUE(GetFileAttributesExP(MountPathR() / "sf0", GetFileExInfoStandard, &info));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(info, *sf0);
}

TEST_P(FUSEPlatformTests, truncate_succeeds)
{
    auto handle = CreateFileP(MountPathW() / "sf0",
                              GENERIC_READ | GENERIC_WRITE,
                              0,
                              nullptr,
                              OPEN_EXISTING,
                              0,
                              Handle<>());

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    ASSERT_TRUE(handle);

    EXPECT_FALSE(SetFilePointer(handle.get(), 0, nullptr, FILE_BEGIN));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(SetEndOfFile(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    FileInfo fileInfo;

    EXPECT_TRUE(GetFileInformationByHandle(handle.get(), &fileInfo.mByHandle));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeLow);
    EXPECT_FALSE(fileInfo.mByHandle.nFileSizeHigh);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileAttributesExP(MountPathO() / "sf0",
                                        GetFileExInfoStandard,
                                        &fileInfo.mByPath) &&
                   GetLastError() == ERROR_SUCCESS && !fileInfo.mByPath.nFileSizeLow &&
                   !fileInfo.mByPath.nFileSizeHigh;
        },
        mDefaultTimeout));

    EXPECT_TRUE(FlushFileBuffers(handle.get()));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            auto info = ClientW()->get("/x/s/sf0");
            return info && !info->mSize;
        },
        mDefaultTimeout));

    auto info = ClientW()->get("/x/s/sf0");

    ASSERT_EQ(info.errorOr(API_OK), API_OK);
    ASSERT_EQ(info->mSize, 0);
}

TEST_P(FUSEPlatformTests, write_fails_when_read_only)
{
    auto handle =
        CreateFileP(MountPathW() / "sf0", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    char dummy;
    DWORD numWritten = 0u;

    EXPECT_FALSE(WriteFile(handle.get(), &dummy, sizeof(dummy), &numWritten, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_ACCESS_DENIED);
    EXPECT_FALSE(numWritten);
}

TEST_P(FUSEPlatformTests, write_append_succeeds)
{
    auto handle = CreateFileP(MountPathW() / "sf0",
                              GENERIC_READ | FILE_APPEND_DATA,
                              0,
                              nullptr,
                              OPEN_EXISTING,
                              0,
                              Handle<>());

    EXPECT_TRUE(handle);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto written = randomBytes(32);
    auto numWritten = 0ul;

    EXPECT_TRUE(WriteFile(handle.get(),
                          &written[0],
                          static_cast<DWORD>(written.size()),
                          &numWritten,
                          nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numWritten, static_cast<DWORD>(written.size()));

    SetFilePointer(handle.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    written.insert(0, "sf0");

    auto read = std::string(written.size(), '\x0');
    auto numRead = 0ul;

    EXPECT_TRUE(
        ReadFile(handle.get(), &read[0], static_cast<DWORD>(written.size()), &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numRead, static_cast<DWORD>(written.size()));
    EXPECT_EQ(read, written);

    SetFilePointer(handle.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    EXPECT_TRUE(WriteFile(handle.get(),
                          &written[0],
                          static_cast<DWORD>(written.size()),
                          &numWritten,
                          nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numWritten, static_cast<DWORD>(written.size()));

    written.append(read);

    read.resize(written.size());

    SetFilePointer(handle.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_TRUE(
        ReadFile(handle.get(), &read[0], static_cast<DWORD>(written.size()), &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numRead, static_cast<DWORD>(written.size()));
    EXPECT_EQ(read, written);

    handle.reset();

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sf0"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

TEST_P(FUSEPlatformTests, write_succeeds)
{
    auto sfxW = CreateFileP(MountPathW() / "sfx",
                            GENERIC_READ | GENERIC_WRITE,
                            0,
                            nullptr,
                            CREATE_NEW,
                            0,
                            Handle<>());

    EXPECT_TRUE(sfxW);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    std::error_code error;

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return fs::exists(MountPathO() / "sfx", error);
        },
        mDefaultTimeout));

    auto sfxO =
        CreateFileP(MountPathO() / "sfx", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, Handle<>());

    EXPECT_TRUE(sfxO);
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto written = randomBytes(32);
    auto numWritten = 0ul;

    EXPECT_TRUE(WriteFile(sfxW.get(),
                          &written[0],
                          static_cast<DWORD>(written.size()),
                          &numWritten,
                          nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numWritten, static_cast<DWORD>(written.size()));

    SetFilePointer(sfxW.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    auto read = std::string(numWritten, '\x0');
    auto numRead = 0ul;

    EXPECT_TRUE(ReadFile(sfxW.get(), &read[0], numWritten, &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numRead, numWritten);
    EXPECT_EQ(read, written);

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileSize(sfxO.get(), nullptr) == numWritten;
        },
        mDefaultTimeout));

    read.assign(32, '\x0');

    EXPECT_TRUE(ReadFile(sfxO.get(), &read[0], numWritten, &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numRead, numWritten);
    EXPECT_EQ(read, written);

    SetFilePointer(sfxW.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    written = randomBytes(64);

    EXPECT_TRUE(WriteFile(sfxW.get(),
                          &written[0],
                          static_cast<DWORD>(written.size()),
                          &numWritten,
                          nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numWritten, static_cast<DWORD>(written.size()));

    EXPECT_TRUE(waitFor(
        [&]()
        {
            return GetFileSize(sfxO.get(), nullptr) == numWritten;
        },
        mDefaultTimeout));

    SetFilePointer(sfxO.get(), 0, nullptr, FILE_BEGIN);

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);

    read.resize(numWritten);

    EXPECT_TRUE(ReadFile(sfxO.get(), &read[0], numWritten, &numRead, nullptr));

    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
    EXPECT_EQ(numRead, numWritten);
    EXPECT_EQ(read, written);

    sfxO.reset();
    sfxW.reset();

    EXPECT_TRUE(DeleteFileP(MountPathW() / "sfx"));
    EXPECT_EQ(GetLastError(), ERROR_SUCCESS);
}

} // testing
} // fuse
} // mega
