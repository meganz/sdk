#include "megafs.h"

#include <mega/common/error_or.h>
#include <mega/common/node_info.h>
#include <mega/common/platform/date_time.h>
#include <mega/common/utility.h>
#include <mega/fuse/common/client.h>
#include <mega/fuse/common/directory_inode.h>
#include <mega/fuse/common/file_inode.h>
#include <mega/fuse/common/file_open_flag.h>
#include <mega/fuse/common/inode.h>
#include <mega/fuse/common/inode_id.h>
#include <mega/fuse/common/inode_info.h>
#include <mega/fuse/common/logging.h>
#include <mega/fuse/common/mount_event.h>
#include <mega/fuse/common/mount_event_type.h>
#include <mega/fuse/common/mount_inode_id.h>
#include <mega/fuse/common/mount_result.h>
#include <mega/fuse/common/ref.h>
#include <mega/fuse/platform/context.h>
#include <mega/fuse/platform/directory_context.h>
#include <mega/fuse/platform/file_context.h>
#include <mega/fuse/platform/library.h>
#include <mega/fuse/platform/mount.h>
#include <mega/fuse/platform/mount_db.h>
#include <mega/fuse/platform/path_adapter.h>
#include <mega/fuse/platform/service_context.h>
#include <mega/fuse/platform/utility.h>

#include <cstring>

namespace mega
{
namespace fuse
{
namespace platform
{

using namespace common;

static bool newAttributeIsAllowed(UINT32 newValue, UINT32 currentValue)
{
    // What attributes are allowed to change
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setfileattributesa
    // We excludes FILE_ATTRIBUTE_OFFLINE as it apprently doesn't apply
    constexpr UINT32 allowed = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
                               FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED |
                               FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM |
                               FILE_ATTRIBUTE_TEMPORARY;

    // What bits is changed
    const UINT32 changed = newValue ^ currentValue;

    // Nothing is changed or changed bits are allowed
    // Below is equal as changed == 0 || (changed & allowed) == changed)
    return (changed & allowed) == changed;
}

NTSTATUS Mount::canDelete(PVOID context)
try
{
    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // Get our hands on the entity's context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Get our hands on the entity's inode.
    auto ref = context_->inode();

    // Inode isn't writable.
    if (ref->permissions() != FULL)
        return STATUS_ACCESS_DENIED;

    // Does the inode represent a directory?
    if (auto directoryRef = ref->directory())
    {
        // Is the directory empty?
        auto hasChildren = directoryRef->hasChildren();

        // Can't determine whether the directory's empty.
        if (!hasChildren)
            return STATUS_UNSUCCESSFUL;

        // Directory isn't empty.
        if (*hasChildren)
            return STATUS_DIRECTORY_NOT_EMPTY;
    }

    // Entity can be deleted.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute canDelete request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

void Mount::cleanup(PVOID context, const std::wstring& path, ULONG flags)
try
{
    // Nothing to do if we're not deleting the entity.
    if (!(flags & FspCleanupDelete))
        return;

    // Get our hands on the context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Try and delete the entity.
    auto result = context_->inode()->unlink();

    // Entity's been deleted.
    if (result == API_OK)
        return;

    // Couldn't delete the entity.
    FUSEWarningF("Couldn't delete entity: %s: %d",
                 fromWideString(path).c_str(),
                 static_cast<int>(result));
}
catch (...)
{
    FUSEErrorF("Couldn't execute cleanup request: %p: %s", context, exceptionMessage().c_str());
}

void Mount::close(PVOID context)
{
    // Get our hands on the context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Delete the context.
    delete context_;
}

NTSTATUS Mount::create(const std::wstring& path,
                       UINT32 options,
                       UINT32 access,
                       PVOID& context,
                       FSP_FSCTL_FILE_INFO& info)
try
{
    // Reject if the originating process is self
    if (isSelfForbidden())
        return STATUS_ACCESS_DENIED;

    // Try and locate the specified node.
    auto name = std::string();
    auto result = inodeDB().lookup(PathAdapter(path), handle(), &name);

    // Node already exists.
    if (result.second == API_OK)
        return STATUS_OBJECT_NAME_COLLISION;

    // Some parent doesn't exist.
    if (result.second != API_FUSE_ENOTFOUND)
        return translate(result.second);

    auto directoryRef = result.first->directory();

    // Sanity.
    assert(directoryRef);

    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // Directory isn't writable.
    if (directoryRef->permissions() != FULL)
        return STATUS_ACCESS_DENIED;

    // Assume caller wants to create a new file.
    auto create = &DirectoryInode::makeFile;

    // Caller wants to create a new directory;
    if ((options & FILE_DIRECTORY_FILE))
        create = &DirectoryInode::makeDirectory;

    // Try and create the new node.
    auto created = (*directoryRef.*create)(*this, name);

    // Couldn't create the new node.
    if (!created)
        return translate(created.error());

    // Latch the new node's description.
    translate(info, *this, std::get<1>(*created));

    // Get our hands on the newly created node.
    auto ref = std::move(std::get<0>(*created));

    // Caller's created a directory.
    if ((directoryRef = ref->directory()))
    {
        // Create a context to represent this directory.
        auto context_ = std::make_unique<DirectoryContext>(directoryRef, *this, false);

        // Caller now owns the context.
        context = context_.release();

        // Directory's been created.
        return STATUS_SUCCESS;
    }

    // Caller's created a file.
    FileOpenFlags flags = 0;

    // Caller wants to append to the file.
    if ((access & FILE_APPEND_DATA))
        flags = FOF_APPEND | FOF_WRITABLE;

    // Caller wants to write data to the file.
    if ((access & FILE_WRITE_DATA))
        flags = FOF_WRITABLE;

    // Try and open the file for writing.
    auto opened = ref->file()->open(*this, flags);

    // Couldn't open the file.
    if (!opened)
        return translate(opened.error());

    // Caller now owns file context.
    context = opened->release();

    // File's been created.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute create request: %s", exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::flush(PVOID context, FSP_FSCTL_FILE_INFO& info)
try
{
    // Caller wants to flush the entire volume.
    if (!context)
        return STATUS_UNSUCCESSFUL;

    // Get our hands on this file's context.
    auto* context_ = reinterpret_cast<Context*>(context)->file();

    // Sanity.
    assert(context);

    // Try and flush any modifications to the cloud.
    auto result = context_->flush();

    // Latch the file's description.
    translate(info, *this, context_->info());

    // Let the caller know if the flush was successful.
    return translate(result);
}
catch (...)
{
    FUSEErrorF("Couldn't execute flush request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::getDirInfoByName(PVOID context, const std::wstring& name, FSP_FSCTL_DIR_INFO& info)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the directory's context.
    auto* context_ = reinterpret_cast<Context*>(context)->directory();

    // Sanity.
    assert(context_);

    // Try and locate the specified child.
    auto ref = context_->get(fromWideString(name));

    // Couldn't locate the child.
    if (!ref)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    // Latch the child's description.
    if (!translate(info, *this, ref->info()))
        return STATUS_OBJECT_NAME_NOT_FOUND;

    // Let the caller know the request was successful.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute getDirInfoByName request: %p: %s",
               context,
               exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::getFileInfo(PVOID context, FSP_FSCTL_FILE_INFO& info)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the entity's context.
    auto* context_ = static_cast<Context*>(context);

    // Desrcibe the entity to the caller.
    translate(info, *this, context_->info());

    // Let the caller know their request was successful.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute getFileInfo request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::getSecurity(PVOID context,
                            PSECURITY_DESCRIPTOR descriptor,
                            SIZE_T& descriptorLength)
try
{
    // Get our hands on the file's context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Retrieve the inode's security descriptor.
    return getSecurity(descriptor, descriptorLength, context_->inode()->info());
}
catch (...)
{
    FUSEErrorF("Couldn't execute getSecurity request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::getSecurity(PSECURITY_DESCRIPTOR descriptor,
                            SIZE_T& descriptorLength,
                            InodeInfo info)
{
    // Sanity.
    assert(descriptor);

    // Assume the inode is read-write.
    auto* descriptor_ = &mMountDB.mReadWriteSecurityDescriptor;

    // Mount or inode is read-only.
    if (!writable() || info.mPermissions != FULL)
        descriptor_ = &mMountDB.mReadOnlySecurityDescriptor;

    // Compute the descriptor's length.
    SIZE_T descriptorLength_ = descriptor_->length();

    // Let the caller know the descriptor's length.
    std::swap(descriptorLength, descriptorLength_);

    // Caller hasn't allocated enough buffer space.
    if (descriptorLength > descriptorLength_)
        return STATUS_BUFFER_OVERFLOW;

    // Copy descriptor to the caller's buffer.
    std::memcpy(descriptor, descriptor_->get(), descriptorLength);

    // Let the caller know they've got the descriptor.
    return STATUS_SUCCESS;
}

NTSTATUS Mount::getSecurityByName(const std::wstring& path,
                                  PUINT32 attributes,
                                  PSECURITY_DESCRIPTOR descriptor,
                                  SIZE_T* descriptorLength)
try
{
    // Reject if the originating process is self
    if (isSelfForbidden())
        return STATUS_ACCESS_DENIED;

    // Try and locate the specified inode.
    auto result = inodeDB().lookup(PathAdapter(path), handle());

    // Couldn't locate the inode.
    if (result.second != API_OK)
        return translate(result.second);

    // Latch this inode's description.
    auto info = result.first->info();

    // Caller wants to know the inode's file attributes.
    if (attributes)
        *attributes = platform::attributes(info, *this);

    // Caller wants the inode's security descriptor.
    if (descriptor)
        return getSecurity(descriptor, *descriptorLength, std::move(info));

    // Let the caller know the request was successful.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute getSecurityByName request:%s", exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::getVolumeInfo(FSP_FSCTL_VOLUME_INFO& info)
try
{
    // Convenience.
    auto& client = mMountDB.client();

    // Ask the client how much storage we've used.
    auto storageInfo = client.storageInfo();

    // Couldn't determine how much storage we've used.
    if (!storageInfo)
        return STATUS_UNSUCCESSFUL;

    // How long can a mount's name be?
    constexpr auto maxLength = sizeof(info.VolumeLabel) / sizeof(WCHAR);

    // Get our hands on the mount's name.
    auto name = toWideString(this->name());

    // Truncate the name as necessary.
    name.resize(std::min(maxLength, name.size()));

    // Populate usage statistics.
    info.FreeSize = static_cast<UINT64>(storageInfo->mAvailable);
    info.TotalSize = static_cast<UINT64>(storageInfo->mCapacity);

    // Populate volume label.
    info.VolumeLabelLength = static_cast<UINT16>(name.size());

    std::memcpy(info.VolumeLabel, name.c_str(), info.VolumeLabelLength);

    // Return control to caller.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute getVolumeInfo request: %s", exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

InodeDB& Mount::inodeDB() const
{
    return mMountDB.mContext.mInodeDB;
}

NTSTATUS Mount::open(const std::wstring& path,
                     UINT32 options,
                     UINT32 access,
                     PVOID& context,
                     FSP_FSCTL_FILE_INFO& info)
try
{
    // Reject if the originating process is self
    if (isSelfForbidden())
        return STATUS_ACCESS_DENIED;

    // Try and locate the specified inode.
    auto result = inodeDB().lookup(PathAdapter(path), handle());

    // Couldn't locate the inode.
    if (result.second != API_OK)
        return translate(result.second);

    auto ref = std::move(result.first);

    // Inode describes a directory.
    if (auto directoryRef = ref->directory())
    {
        // Caller's only interested in files.
        if ((options & FILE_NON_DIRECTORY_FILE))
            return STATUS_FILE_IS_A_DIRECTORY;

        // Latch the directory's description.
        translate(info, *this, directoryRef->info());

        // Create a context to represent this directory.
        auto context_ = std::make_unique<DirectoryContext>(directoryRef, *this, path.empty());

        // Caller now owns the directory's context.
        context = context_.release();

        // Let the caller know the directory's opened.
        return STATUS_SUCCESS;
    }

    // Inode describes a file but the caller wants a directory.
    if ((options & FILE_DIRECTORY_FILE))
        return STATUS_NOT_A_DIRECTORY;

    FileOpenFlags flags = 0;

    // Compute open flags.
    if ((access & FILE_APPEND_DATA))
        flags = FOF_APPEND | FOF_WRITABLE;

    if ((access & FILE_WRITE_DATA))
        flags = FOF_WRITABLE;

    // Get our hands on the file's inode.
    auto fileRef = ref->file();

    // Try and open the file.
    auto opened = fileRef->open(*this, flags);

    // Couldn't open the file.
    if (!opened)
        return translate(opened.error());

    // Latch the file's description.
    translate(info, *this, fileRef->info());

    // Caller know owns the file's context.
    context = opened->release();

    // Let the caller know the file's opened.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute open request: %s", exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::overwrite(UINT32 attributes,
                          PVOID context,
                          FSP_FSCTL_FILE_INFO& info,
                          BOOLEAN replaceAttributes)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the file's context.
    auto* context_ = reinterpret_cast<Context*>(context)->file();

    // Sanity.
    assert(context_);

    // What are the file's current attributes?
    UINT32 oldAttributes = platform::attributes(context_->info(), *this);

    // Caller wants to merge rather than replace the file's attributes.
    if (!replaceAttributes)
        attributes |= oldAttributes;

    // Normalize attributes for comparison.
    if (!attributes)
        attributes |= FILE_ATTRIBUTE_NORMAL;

    // Make sure we aren't changing any disallowed attributes.
    if (!newAttributeIsAllowed(attributes, oldAttributes))
        return STATUS_ACCESS_DENIED;

    // Try and truncate the file.
    auto result = context_->truncate(0, false);

    // Can't truncate the file.
    if (result != API_OK)
        return translate(result);

    // Latch the file's description.
    translate(info, *this, context_->info());

    // File's been overwritten.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute overwrite request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::read(PVOID context, PVOID buffer, UINT64 offset, ULONG length, ULONG& /*numRead*/)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the context.
    auto* context_ = reinterpret_cast<Context*>(context)->file();

    // Sanity.
    assert(context_);

    // Called when our read has completed.
    auto read = [context_, this](auto&, auto buffer, auto hint, auto result)
    {
        auto response = std::make_unique<FSP_FSCTL_TRANSACT_RSP>();

        // Prepare for response.
        response->Hint = hint;
        response->Kind = FspFsctlTransactReadKind;
        response->Size = sizeof(*response);

        // Couldn't read the file.
        if (!result)
            return mDispatcher.reply(*response, result.error());

        // Let the caller know how much data was read.
        response->IoStatus.Information = static_cast<ULONG>(result->size());

        // Caller's hit the end of the file.
        if (!response->IoStatus.Information)
            return mDispatcher.reply(*response, STATUS_END_OF_FILE);

        // Populate caller's buffer.
        std::memcpy(buffer, result->data(), result->size());

        // Let the caller know their read was successful.
        mDispatcher.reply(*response, STATUS_SUCCESS);
    }; // read

    // Actually perform the read.
    context_->read(std::bind(read,
                             mActivities.begin(),
                             buffer,
                             mDispatcher.request().Hint,
                             std::placeholders::_1),
                   static_cast<m_off_t>(offset),
                   length);

    // Let the caller know their read is underway.
    return STATUS_PENDING;
}
catch (...)
{
    FUSEErrorF("Couldn't execute read request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::readDirectory(PVOID context,
                              const std::string& /*pattern*/,
                              const std::string& marker,
                              PVOID buffer,
                              ULONG length,
                              ULONG& /*numWritten*/)
try
{
    // Get our hands on the directory's context.
    auto* context_ = reinterpret_cast<DirectoryContext*>(context);

    // Get our hands on the request's "hint."
    auto hint = mDispatcher.request().Hint;

    // Actually reads the directory.
    auto read = [=](Activity&, const Task&)
    {
        // Allocate space for our response.
        auto response = std::make_unique<FSP_FSCTL_TRANSACT_RSP>();

        // Try and populate response with directory entries.
        try
        {
            auto numWritten = 0ul;

            // Populate directory entries.
            context_->get(marker, buffer, length, *this, numWritten);

            // Populate response.
            std::memset(response.get(), 0, sizeof(*response));

            response->Hint = hint;
            response->Kind = FspFsctlTransactQueryDirectoryKind;
            response->Size = sizeof(*response);
            response->IoStatus.Information = static_cast<UINT32>(numWritten);

            // Notify File Explorer
            //
            // NOTE: This is called here (after directory entries are read) because:
            // - It ensures the folder is actually opened before notification.
            // - Placing this in open() (for both files and directories, it has timing
            //   problem if only called for openning directories) increases CPU usage (~2%+)
            //   when opening large folders, so this is more efficient.
            mMountDB.notifyFileExplorerSetter();

            // Send response to caller.
            mDispatcher.reply(*response, STATUS_SUCCESS);
        }
        catch (...)
        {
            FUSEErrorF("Couldn't execute readDirectory request: %p: %s",
                       context,
                       exceptionMessage().c_str());

            mDispatcher.reply(*response, STATUS_UNSUCCESSFUL);
        }
    }; // read

    // Schedule the read for execution.
    mExecutor.execute(std::bind(std::move(read), mActivities.begin(), std::placeholders::_1), true);

    // Let the caller know their request is in progress.
    return STATUS_PENDING;
}
catch (...)
{
    FUSEErrorF("Couldn't execute readDirectory request: %p: %s",
               context,
               exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::rename(PVOID context, const std::wstring& targetPath, BOOLEAN replace)
try
{
    // Get our hands on this inode's context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // Try and move the source into its new location.
    auto result = context_->inode()->move(PathAdapter(targetPath), handle(), replace);

    // Let the system know if the source was moved to target.
    return translate(result);
}
catch (...)
{
    FUSEErrorF("Couldn't execute rename request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::setBasicInfo(PVOID context,
                             UINT32 attributes,
                             UINT64 created,
                             UINT64 /*accessed*/,
                             UINT64 written,
                             UINT64 /*changed*/,
                             FSP_FSCTL_FILE_INFO& info)
try
{
    // Get our hands on this inode's context.
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Get our hands on the inode.
    auto ref = context_->inode();

    // Latch the inode's current description
    translate(info, *this, ref->info());

    // User wants to modify the file's attributes.
    if (attributes != INVALID_FILE_ATTRIBUTES)
    {
        // Normalize attributes for comparison.
        if (!attributes)
            attributes = FILE_ATTRIBUTE_NORMAL;

        // Deny if any change isn't in allowed
        if (!newAttributeIsAllowed(attributes, info.FileAttributes))
            return STATUS_ACCESS_DENIED;
    }

    // Caller isn't allowed to change creation time.
    if (created && created != info.CreationTime)
        return STATUS_ACCESS_DENIED;

    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // Inode isn't writable.
    if (ref->permissions() != FULL)
        return STATUS_ACCESS_DENIED;

    // Caller doesn't want to change the inode's modification time.
    if (!written)
        return STATUS_SUCCESS;

    auto fileRef = ref->file();

    // Directories don't have a mutable modification time.
    if (!fileRef)
        return STATUS_SUCCESS;

    // Try and change the file's modification time.
    auto result = fileRef->touch(*this, DateTime(written));

    // Latch the file's current description.
    translate(info, *this, ref->info());

    // Let the caller know if the modification time was changed.
    return translate(result);
}
catch (...)
{
    FUSEErrorF("Couldn't execute setBasicInfo request: %p: %s",
               context,
               exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS
Mount::setFileSize(PVOID context, UINT64 size, BOOLEAN allocated, FSP_FSCTL_FILE_INFO& info)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the file's context.
    auto* context_ = reinterpret_cast<Context*>(context)->file();

    // Sanity.
    assert(context_);

    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // File isn't writable.
    if (context_->inode()->permissions() != FULL)
        return STATUS_ACCESS_DENIED;

    // Try and set the file's size.
    // If allocated is true, it means that WinFsp is requesting either file-space preallocation
    // or file truncation. In the former case, the underlying implementation can simply return
    // success and must not change the actual file size.
    auto result = context_->truncate(static_cast<m_off_t>(size), allocated);

    // Couldn't set the file's size.
    if (result != API_OK)
        return translate(result);

    // Latch the file's description.
    translate(info, *this, context_->info());

    // Let the caller know the file's size has been changed.
    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute setFileSize request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS Mount::setSecurity(PVOID context,
                            SECURITY_INFORMATION security,
                            PSECURITY_DESCRIPTOR desired)
try
{
    auto* context_ = reinterpret_cast<Context*>(context);

    // Sanity.
    assert(context_);

    // Mount isn't writable.
    if (!writable())
        return STATUS_ACCESS_DENIED;

    // Inode isn't writable.
    if (context_->inode()->permissions() != FULL)
        return STATUS_ACCESS_DENIED;

    // Create a mutable copy of this inode's security descriptor.
    auto descriptor = mMountDB.mReadWriteSecurityDescriptor;

    // Try and perform the requested updates.
    auto result = descriptor.modify(desired, security);

    // Couldn't update the descriptor.
    if (result != ERROR_SUCCESS)
        return FspNtStatusFromWin32(result);

    // Make sure the descriptor hasn't changed.
    if (descriptor != mMountDB.mReadWriteSecurityDescriptor)
        return STATUS_ACCESS_DENIED;

    return STATUS_SUCCESS;
}
catch (...)
{
    FUSEErrorF("Couldn't execute setSecurity request: %p: %s", context, exceptionMessage().c_str());
    return STATUS_UNSUCCESSFUL;
}

void Mount::stopped(BOOLEAN /*normally*/) {}

NTSTATUS Mount::write(PVOID context,
                      PVOID buffer,
                      UINT64 offset,
                      ULONG length,
                      BOOLEAN append,
                      BOOLEAN noGrow,
                      ULONG& /*numWritten*/,
                      FSP_FSCTL_FILE_INFO& /*info*/)
try
{
    // Sanity.
    assert(context);

    // Get our hands on the file's context.
    auto* context_ = reinterpret_cast<Context*>(context)->file();

    // Sanity.
    assert(context_);

    // Get our hands on the request's "hint."
    auto hint = mDispatcher.request().Hint;

    // Called when our write has completed.
    auto written = [=, activity = mActivities.begin()](auto result)
    {
        // Allocate a response object.
        auto response = std::make_unique<FSP_FSCTL_TRANSACT_RSP>();

        // Populate response object.
        response->Hint = hint;
        response->Kind = FspFsctlTransactWriteKind;
        response->Size = sizeof(*response);

        // Couldn't write data to the file.
        if (!result)
            return mDispatcher.reply(*response, result.error());

        // Let the caller know how much data was written.
        response->IoStatus.Information = static_cast<UINT32>(*result);

        // Let the caller know the write was successful.
        mDispatcher.reply(*response, STATUS_SUCCESS);
    }; // written

    // Caller wants to append data to the end of the file.
    if (append)
    {
        // Try and append data to the end of the file.
        context_->append(std::move(written), buffer, static_cast<m_off_t>(length));

        // Let our caller know the request is in progress.
        return STATUS_PENDING;
    }

    // Try and write data to the file.
    context_->write(std::move(written),
                    buffer,
                    static_cast<m_off_t>(length),
                    static_cast<m_off_t>(offset),
                    noGrow);

    // Let the caller know the write is underway.
    return STATUS_PENDING;
}
catch (...)
{
    FUSEErrorF("Couldn't execute write request: %p: %s", context, exceptionMessage().c_str());

    return STATUS_UNSUCCESSFUL;
}

// Check if the request's originating process is this process and forbidden
// Don't allow SDK to access the mount if the request is from itself as it will have deadlock issues
// due to single-threaded execution loop of the SDK.
//
// @return true is self and is forbidden, otherwise false
//
// Note: FspFileSystemOperationProcessId only provides valid information for
// getSecurityByName, open, and create operations. This may change in future
// versions of the FSP
bool Mount::isSelfForbidden() const
{
    if (allowSelfAccess())
        return false;

    const auto originatingPid = FspFileSystemOperationProcessId();
    assert(originatingPid);

    return originatingPid != 0 && GetCurrentProcessId() == originatingPid;
}

Mount::Mount(const MountInfo& info, MountDB& mountDB):
    fuse::Mount(info, mountDB),
    mActivities(),
    mDispatcher(*this, info.mPath),
    mExecutor(mountDB.executorFlags(), logger())
{
    mDispatcher.start(info.mPath);

    // Let observers know the mount's functional.
    enabled();

    FUSEDebugF("Mount constructed: %s", path().toPath(false).c_str());
}

Mount::~Mount()
{
    // Stop the dispatcher first so WinFSP delivers no new requests, then drain any
    // already-accepted ones. Doing it in this order avoids a window where a late request
    // could be scheduled after the drain and then abandoned (never replied) during
    // executor teardown, leaving a pending IRP that holds the volume open.
    mDispatcher.stop();

    // Wait for all outstanding requests to complete.
    mActivities.waitUntilIdle();

    FUSEDebugF("Mount destroyed: %s", path().toPath(false).c_str());
}

void Mount::invalidateAttributes(InodeID) {}

void Mount::invalidateData(InodeID, m_off_t /*offset*/, m_off_t /*size*/) {}

void Mount::invalidateData(InodeID) {}

void Mount::invalidateEntry(const std::string& /*name*/, InodeID /*child*/, InodeID /*parent*/) {}

void Mount::invalidateEntry(const std::string& /*name*/, InodeID /*parent*/) {}

InodeID Mount::map(MountInodeID id) const
{
    return InodeID::from(id);
}

MountInodeID Mount::map(InodeID id) const
{
    return MountInodeID(id);
}

NormalizedPath Mount::path() const
{
    return mDispatcher.path();
}

MountResult Mount::remove()
{
    // Remove the mount from memory.
    mMountDB.remove(*this);

    // Let the caller know the mount's been removed.
    return MOUNT_SUCCESS;
}

} // platform
} // fuse
} // mega
