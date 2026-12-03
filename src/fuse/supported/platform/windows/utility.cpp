#include <mega/common/platform/date_time.h>
#include <mega/fuse/common/constants.h>
#include <mega/fuse/common/inode_info.h>
#include <mega/fuse/common/logging.h>
#include <mega/fuse/platform/mount.h>
#include <mega/fuse/platform/utility.h>

#include <cstring>

namespace mega
{
namespace fuse
{
namespace platform
{

static FSP_FSCTL_DIR_INFO* translate(FSP_FSCTL_DIR_INFO& destination,
                                     const Mount& mount,
                                     const std::wstring& name,
                                     std::size_t size,
                                     const InodeInfo& source);

DWORD attributes(const InodeInfo& info, const Mount& mount)
{
    // Inode's a directory.
    if (info.mIsDirectory)
        return FILE_ATTRIBUTE_DIRECTORY;

    // Inode's a read-only file.
    if (!mount.writable() || info.mPermissions != FULL)
        return FILE_ATTRIBUTE_READONLY;

    // Inode's a writable file.
    return FILE_ATTRIBUTE_NORMAL;
}

std::string fromWideString(const wchar_t* value, std::size_t length)
{
    // String's empty.
    if (!length)
        return std::string();

    // How much buffer space do we need?
    auto required = WideCharToMultiByte(CP_UTF8,
                                        0,
                                        value,
                                        static_cast<int>(length),
                                        nullptr,
                                        0,
                                        nullptr,
                                        nullptr);

    // Couldn't determine buffer requirements.
    if (!required)
        throw FUSEErrorF("Couldn't compute length of wide-string: %u", GetLastError());

    std::string buffer(required, '\x0');

    // Translate the wide-string to UTF-8.
    if (!WideCharToMultiByte(CP_UTF8,
                             0,
                             value,
                             static_cast<int>(length),
                             &buffer[0],
                             static_cast<int>(required),
                             nullptr,
                             nullptr))
        throw FUSEErrorF("Couldn't translate wide-string to UTF-8: %u", GetLastError());

    // Return buffer to caller.
    return buffer;
}

std::string fromWideString(const std::wstring& value)
{
    return fromWideString(value.c_str(), value.size());
}

// Returns the error NormalizeString(...) failed with.
//
// Only called once NormalizeString(...) has returned a value <= 0, which is
// how it signals failure. The last error is documented to be one of
// ERROR_INSUFFICIENT_BUFFER, ERROR_INVALID_PARAMETER,
// ERROR_NO_UNICODE_TRANSLATION or ERROR_SUCCESS, the last meaning "completed
// successfully but yielded no results."
//
// That last case is only meaningful for an empty input, which normalize(...)
// answers for itself without calling NormalizeString(...). For the non-empty
// input we're always called with, no result can't be a true answer: NFC never
// maps a non-empty string to an empty one. So rather than report success and
// leave the output untouched, which would have the caller proceed with an
// empty path, report a failure whose cause is unknown.
static DWORD normalizeError()
{
    auto error = GetLastError();

    if (error == ERROR_SUCCESS)
        return ERROR_GEN_FAILURE;

    return error;
}

DWORD normalize(const std::wstring& value, std::wstring& normalized, std::size_t& position)
{
    // String's empty.
    if (value.empty())
    {
        normalized.clear();
        return ERROR_SUCCESS;
    }

    // How much space does our buffer need?
    auto required =
        NormalizeString(NormalizationC, value.c_str(), static_cast<int>(value.size()), nullptr, 0);

    // Couldn't determine length of buffer.
    if (required <= 0)
        return normalizeError();

    std::wstring buffer(static_cast<std::size_t>(required), L'\x0');

    // Try and normalize the string.
    //
    // The sizing call above only returns an estimate. If it's too small, the
    // call below fails with ERROR_INSUFFICIENT_BUFFER and returns the negative
    // of the size that's actually required, so we grow the buffer to that and
    // try again. The number of attempts is bounded, as in the loop that the
    // NormalizeString documentation gives for this.
    //
    // Note that the sizing call succeeds for malformed input: it's this call
    // that fails, with ERROR_NO_UNICODE_TRANSLATION, when value contains an
    // unpaired surrogate or a noncharacter.
    constexpr auto maxAttempts = 10;

    for (auto attempt = 0; attempt < maxAttempts; ++attempt)
    {
        required = NormalizeString(NormalizationC,
                                   value.c_str(),
                                   static_cast<int>(value.size()),
                                   &buffer[0],
                                   static_cast<int>(buffer.size()));

        // String's been normalized.
        if (required > 0)
        {
            // Trim the buffer down to size.
            buffer.resize(static_cast<std::size_t>(required));

            // Return normalized string to caller.
            normalized = std::move(buffer);

            return ERROR_SUCCESS;
        }

        auto error = normalizeError();

        // The string contains invalid Unicode. NormalizeString(...) returns
        // the negative of the index at which it found it, so let the caller
        // know where that was.
        if (error == ERROR_NO_UNICODE_TRANSLATION)
            position = static_cast<std::size_t>(-required);

        // Couldn't normalize the string, and not because the buffer's too
        // small. A zero return with ERROR_INSUFFICIENT_BUFFER would leave us
        // with no size to retry with, so treat that as a failure too.
        if (error != ERROR_INSUFFICIENT_BUFFER || required == 0)
            return error;

        // Buffer's too small: grow it to the size we've been told we need.
        buffer.resize(static_cast<std::size_t>(-required), L'\x0');
    }

    // Ran out of attempts without the buffer ever being large enough.
    return ERROR_INSUFFICIENT_BUFFER;
}

std::wstring toWideString(const std::string& value)
{
    // String's empty.
    if (value.empty())
        return std::wstring();

    // How large does our buffer need to be?
    auto required =
        MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);

    // Couldn't determine buffer length.
    if (!required)
        throw FUSEErrorF("Couldn't compute length of UTF-8 string: %u", GetLastError());

    std::wstring buffer(required, L'\x0');

    // Translate our UTF-8 string into a wide-string.
    if (!MultiByteToWideChar(CP_UTF8,
                             0,
                             value.c_str(),
                             static_cast<int>(value.size()),
                             &buffer[0],
                             static_cast<int>(buffer.size())))
        throw FUSEErrorF("Couldn't translate UTF-8 string to wide-string: %u", GetLastError());

    // Return wide-string to caller.
    return buffer;
}

void translate(FSP_FSCTL_FILE_INFO& destination, const Mount& mount, const InodeInfo& source)
{
    using common::DateTime;

    // Make sure destination's in a well-defined state.
    std::memset(&destination, 0, sizeof(destination));

    destination.ChangeTime = DateTime(source.mModified);
    destination.CreationTime = destination.ChangeTime;
    destination.FileAttributes = attributes(source, mount);
    destination.IndexNumber = source.mID.toU64();
    destination.LastAccessTime = destination.ChangeTime;
    destination.LastWriteTime = destination.ChangeTime;

    if (source.mIsDirectory)
        return;

    destination.AllocationSize = static_cast<UINT64>(source.mSize);
    destination.FileSize = destination.AllocationSize;
}

FSP_FSCTL_DIR_INFO* translate(FSP_FSCTL_DIR_INFO& destination,
                              const Mount& mount,
                              const InodeInfo& source)
{
    // Translate name into a wide string.
    auto name = toWideString(source.mName);

    // Name's too long to be reported.
    if (name.size() > MaxNameLength)
        return nullptr;

    // Compute buffer's length.
    auto size = sizeof(destination) + sizeof(wchar_t) * name.size();

    // Populate buffer and return reference to caller.
    return translate(destination, mount, name, size, source);
}

FSP_FSCTL_DIR_INFO* translate(std::vector<uint8_t>& destination,
                              const Mount& mount,
                              const std::string& name,
                              const InodeInfo& source)
{
    // Convenience.
    FSP_FSCTL_DIR_INFO* buffer;

    // Translate the inode's name into a wide-string.
    auto name_ = toWideString(name);

    // Name's too long to be reported.
    if (name_.size() > MaxNameLength)
        return nullptr;

    // Make sure our buffer is large enough.
    destination.resize(sizeof(*buffer) + sizeof(wchar_t) * name_.size());

    // So we can easily populate our buffer.
    buffer = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(&destination[0]);

    // Populate buffer and return reference to caller.
    return translate(*buffer, mount, name_, destination.size(), source);
}

NTSTATUS translate(Error result)
{
    switch (result)
    {
        case API_EEXIST:
            return STATUS_OBJECT_NAME_COLLISION;
        case API_ENOENT:
            return STATUS_OBJECT_PATH_NOT_FOUND;
        case API_FUSE_ENOTDIR:
            return STATUS_NOT_A_DIRECTORY;
        case API_FUSE_EISDIR:
            return STATUS_FILE_IS_A_DIRECTORY;
        case API_FUSE_ENOTFOUND:
            return STATUS_OBJECT_NAME_NOT_FOUND;
        case API_OK:
            return STATUS_SUCCESS;
        default:
            return STATUS_UNSUCCESSFUL;
    }
}

FSP_FSCTL_DIR_INFO* translate(FSP_FSCTL_DIR_INFO& destination,
                              const Mount& mount,
                              const std::wstring& name,
                              std::size_t size,
                              const InodeInfo& source)
{
    // Specify buffer's length.
    destination.Size = static_cast<UINT16>(size);

    // Make sure reserved bytes are zero.
    std::memset(destination.Padding, 0, sizeof(destination.Padding));

    // Populate file name.
    std::memcpy(destination.FileNameBuf, name.c_str(), destination.Size - sizeof(destination));

    // Populate file attributes.
    translate(destination.FileInfo, mount, source);

    // Return buffer's address to caller.
    return &destination;
}

} // platform
} // fuse
} // mega
