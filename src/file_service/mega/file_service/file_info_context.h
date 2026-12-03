#include <mega/common/activity_monitor.h>
#include <mega/common/instance_logger.h>
#include <mega/common/shared_mutex.h>
#include <mega/file_service/application_data_forward.h>
#include <mega/file_service/file_id.h>
#include <mega/file_service/file_info_context_forward.h>
#include <mega/file_service/file_range_forward.h>
#include <mega/file_service/file_service_context_forward.h>
#include <mega/file_service/file_structure_mutex.h>
#include <mega/file_service/file_verification.h>
#include <mega/types.h>

#include <cstddef>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace mega
{
namespace file_service
{

class FileInfoContext
{
    // Retrieve one of our properties in a thread-safe manner.
    template<typename T>
    auto get(T FileInfoContext::* const property) const;

    // Set one of our properties in a thread-safe manner.
    template<typename T, typename U>
    void set(T FileInfoContext::*property, U&& value);

    // Logs instance lifetime.
    common::InstanceLogger<FileInfoContext> mInstanceLogger;

    // When was the file last accessed?
    std::int64_t mAccessed;

    // Makes sure mService isn't destroyed until we are.
    common::Activity mActivity;

    // How much disk space has been allocated to this file?
    std::uint64_t mAllocatedSize;

    // Whether this file's been locally modified.
    bool mDirty;

    // How long does this file play for?
    const std::optional<std::uint32_t> mDuration;

    // The node in the cloud this file is associated with, if any.
    NodeHandle mHandle;

    // The unique identifier for this file.
    const FileID mID;

    // Serializes access to our members.
    mutable common::SharedMutex mLock;

    // Is this file managed by the service?
    bool mManaged;

    // The time the file was last modified.
    std::int64_t mModified;

    // Has this file been removed?
    bool mRemoved;

    // How large does the filesystem say this file is?
    std::uint64_t mReportedSize;

    // The service managing this instance.
    FileServiceContext& mService;

    // How large is this file conceptually?
    std::uint64_t mSize;

    // Serializes operations that alter this file's location.
    mutable FileStructureMutex mStructureMutex;

    // Has this file's content been verified against its node's MAC?
    FileVerification mVerification;

public:
    FileInfoContext(std::int64_t accessed,
                    common::Activity activity,
                    std::uint64_t allocatedSize,
                    bool dirty,
                    std::optional<std::uint32_t> duration,
                    NodeHandle handle,
                    FileID id,
                    bool managed,
                    std::int64_t modified,
                    std::uint64_t reportedSize,
                    FileServiceContext& service,
                    std::uint64_t size,
                    bool verified);

    ~FileInfoContext();

    // Set the file's last access time.
    std::int64_t accessed(std::int64_t accessed);

    // When was this file last accessed?
    std::int64_t accessed() const;

    // Update this file's allocated size.
    void allocatedSize(std::uint64_t allocatedSize);

    // How much disk space has been allocated to this file?
    std::uint64_t allocatedSize() const;

    // What is the estimated bitrate of this file?
    //
    // Meaningful only for media files such as videos.
    std::optional<std::uint64_t> bitrate() const;

    // Has the file been locally modified?
    bool dirty() const;

    // How long does this file play for?
    //
    // Meaningful only for media files such as videos.
    std::optional<std::uint32_t> duration() const;

    // Signal that this file has been flushed to the cloud.
    void flushed(NodeHandle handle);

    // What node is this file associated with?
    auto handle() const -> NodeHandle;

    // What is this file's identifier?
    auto id() const -> FileID;

    // Acquire a read lock on this instance.
    void lock_shared() const;

    // Specify whether this file is managed by the service.
    void managed(bool managed);

    // Is this file managed by the service?
    bool managed() const;

    // Update the file's access and modification time.
    void modified(std::int64_t accessed,
                  const ApplicationData& applicationData,
                  std::int64_t modified);

    // When was this file last modified?
    auto modified() const -> std::int64_t;

    // Specify whether this file has been removed.
    void removed(std::true_type);

    // Has this file been removed?
    bool removed() const;

    // Update this file's reported size.
    void reportedSize(std::uint64_t reportedSize);

    // How large does the filesystem say this file is?
    std::uint64_t reportedSize() const;

    // How large is this file conceptually?
    std::uint64_t size() const;

    // Retrieve a reference to this file's structure mutex.
    FileStructureMutex& structureMutex() const;

    // Signal that the file has been truncated.
    void truncated(const ApplicationData& applicationData,
                   std::int64_t modified,
                   std::uint64_t size);

    // Release a read lock held on this instance.
    void unlock_shared() const;

    // Update this file's verification state.
    void verification(FileVerification verification);

    // Has this file's content been verified against its node's MAC?
    FileVerification verification() const;

    // Signal that data has been written to the file.
    void written(const ApplicationData& applicationData,
                 std::int64_t modified,
                 const FileRange& range);
}; // FileInfoContext

} // file_service
} // mega
