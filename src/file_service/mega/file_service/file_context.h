#pragma once

#include <mega/auto_file_handle.h>
#include <mega/common/activity_monitor.h>
#include <mega/common/database_forward.h>
#include <mega/common/instance_logger.h>
#include <mega/common/lock_forward.h>
#include <mega/common/node_key_data.h>
#include <mega/common/statistics.h>
#include <mega/common/task_queue.h>
#include <mega/common/transaction_forward.h>
#include <mega/file_service/buffer_pointer.h>
#include <mega/file_service/file_append_request_forward.h>
#include <mega/file_service/file_buffer_pointer.h>
#include <mega/file_service/file_callbacks.h>
#include <mega/file_service/file_context_forward.h>
#include <mega/file_service/file_context_pointer.h>
#include <mega/file_service/file_fetch_request_forward.h>
#include <mega/file_service/file_flush_request_forward.h>
#include <mega/file_service/file_forward.h>
#include <mega/file_service/file_info_context_pointer.h>
#include <mega/file_service/file_info_forward.h>
#include <mega/file_service/file_range_forward.h>
#include <mega/file_service/file_range_map.h>
#include <mega/file_service/file_range_set.h>
#include <mega/file_service/file_range_vector.h>
#include <mega/file_service/file_read_request_forward.h>
#include <mega/file_service/file_read_request_set.h>
#include <mega/file_service/file_read_write_state.h>
#include <mega/file_service/file_reclaim_request_forward.h>
#include <mega/file_service/file_remove_request_forward.h>
#include <mega/file_service/file_request_list.h>
#include <mega/file_service/file_request_traits.h>
#include <mega/file_service/file_service_context_forward.h>
#include <mega/file_service/file_service_options_forward.h>
#include <mega/file_service/file_structure_mutex_forward.h>
#include <mega/file_service/file_touch_request_forward.h>
#include <mega/file_service/file_truncate_request.h>
#include <mega/file_service/file_write_request_forward.h>
#include <mega/file_service/read_tag.h>
#include <mega/scoped_helpers.h>
#include <mega/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

namespace mega
{
namespace file_service
{

class FileContext final: public std::enable_shared_from_this<FileContext>
{
    // RAII helper that completes a request when it goes out of scope.
    template<typename Request>
    class DeferredCompletion;

    // Tracks state necessary for download.
    class DownloadContext;

    // Convenience.
    using DownloadContextPtr = std::shared_ptr<DownloadContext>;
    using DownloadContextPtrList = std::list<DownloadContextPtr>;

    // Bundles state related to a particular download category.
    struct DownloadCategory
    {
        DownloadCategory(bool isStreaming, uint32_t alphaDown, uint32_t alphaUp);

        // Computes the average bitrate of this download category.
        common::AsymmetricEma mAverager;

        // Tracks this category's active downloads.
        FileRangeMap<DownloadContextPtr> mInProgress;

        // True if this category represents a streaming transfer.
        bool mIsStreaming;
    }; // DownloadCategory

    // Tracks state necessary for fetch.
    class FetchContext;

    // Tracks state necessary for flush.
    class FlushContext;

    // Tracks state necessary for reclaim.
    class ReclaimContext;

    // Tracks state necessary for verification.
    class VerifyContext;

    // Convenience.
    using FetchContextPtr = std::shared_ptr<FetchContext>;
    using FlushContextPtr = std::shared_ptr<FlushContext>;
    using FlushContextWeakPtr = std::weak_ptr<FlushContext>;
    using ReclaimContextPtr = std::shared_ptr<ReclaimContext>;
    using VerifyContextPtr = std::shared_ptr<VerifyContext>;

    // Max depth of user callback in chain to avoid infinite stack growth
    static constexpr unsigned short MAX_CALLBACK_DEPTH{5};

    // Add a range to the database.
    void addRange(const FileRange& range, common::Transaction& transaction);

    // Adds a new download for a given range to the specified category.
    //
    // Returns an object that will begin the download on destrution.
    auto addScopedDownload(DownloadCategory& category, const FileRange& range) -> ScopedDestructor;

    // Cancel all downloads contained within the specified range.
    auto cancel(const DownloadCategory& category, const FileRange& range) -> DownloadContextPtrList;
    auto cancel(const FileRange& range) -> std::future<void>;

    // Cancel a pending request.
    void cancel(FileRequest& request);

    // Cancel any downloads and pending requests.
    void cancel();

    // Cancel any flush that's currently in progress.
    //
    // This function will not cancel any flushes that are queued to execute in the future.
    void cancelFlushInProgress(bool dueToWrite);

    // Called when a file read request has been completed.
    //
    // When onCurrentThread is true the caller must have released every lock, as
    // the user's callback is invoked synchronously on this thread.
    void completed(BufferPtr buffer, FileReadRequest&& request, bool onCurrentThread);

    // Called when a file request has been completed.
    //
    // When onCurrentThread is true the completion (the user's callback)
    // runs synchronously on the calling thread instead of being handed to a worker,
    // the caller must hold no locks. When false the completion is queued on the executor.
    template<typename Request, typename Result, typename... Captures>
    auto completed(Request&& request, Result result, bool onCurrentThread, Captures&&... captures)
        -> std::enable_if_t<IsFileRequestV<Request>>;

    // Called to complete all file read requests within range.
    std::size_t completed(const FileRange& range);

    // Complete the request on disk if can and update request accordingly
    // Return true if it is completed, otherwise false
    //
    // If onCurrentThread is true, the caller does inline completion. The lock is RELEASED first and
    // the user's callback is invoked on the calling thread. When this function returns true with a
    // true onCurrentThread, the lock is no longer held and the caller must return immediately
    // without touching any lock-protected state.
    bool completeReadIfOnDisk(std::unique_lock<std::recursive_mutex>& lock,
                              FileReadRequest& request,
                              bool onCurrentThread);

    // Dispatch all read requests within range.
    template<typename Dispatcher>
    std::size_t dispatch(Dispatcher&& dispatcher, const FileRange& range);

    // If the request is executable, acquire the appropriate read/write lock.
    bool executable(std::unique_lock<std::mutex>& lock, const FileRequest& request);
    // Check if a request can be executed or not.
    bool executableCheck(std::unique_lock<std::mutex>& lock, const FileRequest& request);

    // Check whether this class of request can be executed.
    // If checkOnly is true, only validate without acquiring the read/write lock.
    bool executable(bool checkOnly, std::unique_lock<std::mutex>& lock, FileReadRequestTag tag);
    bool executable(bool checkOnly, std::unique_lock<std::mutex>& lock, FileWriteRequestTag tag);

    // Try and execute an append request.
    void execute(FileAppendRequest& request);

    // Try and execute a fetch request.
    void execute(FileFetchRequest& request);

    // Try and execute a flush request.
    void execute(FileFlushRequest request);

    // Try and execute a read request.
    void execute(FileReadRequest& request);

    // Try and execute a normal read request.
    void execute(FileReadRequest& request, const NormalReadTag&);

    // Try and execute a stream read request.
    void execute(FileReadRequest& request, const StreamReadTag&);

    // Try and execute a reclaim request.
    void execute(FileReclaimRequest& request);

    // Try and execute a touch request.
    void execute(FileTouchRequest& request);

    // Try and execute a truncate request.
    void execute(FileTruncateRequest& request);

    // Try and execute a write request.
    void execute(FileWriteRequest& request);

    // Try and execute a request.
    void execute(FileRequest& request);

    // Execute zero or more queued requests.
    void execute();

    // Execute a request, translating any uncaught exceptions into an error code.
    template<typename Request>
    auto executeCommon(Request&& request) -> std::enable_if_t<IsFileRequestV<Request>>;

    // Execute a request if possible otherwise queue it for later execution.
    template<typename Request>
    auto executeOrQueue(Request&& request) -> std::enable_if_t<IsFileRequestV<Request>>;

    // Called when a request of a particular class has executed.
    void executed(FileReadRequestTag tag);
    void executed(FileWriteRequestTag tag);

    // Called to fail all read requests within range.
    void failed(const FileRange& range, FileResult result);

    // Fetch all of this file's data and verify it against the node's MAC.
    void fetchVerified(FileFetchRequest request);

    // Increase this file's size.
    auto grow(const FileTruncateRequest& request)
        -> std::pair<std::unique_lock<std::recursive_mutex>, std::int64_t>;

    // Does this context have any pending requests?
    bool hasPendingRequests() const;

    // Return the last normal read activity time, used for cancel unused downloads for normal reads
    std::chrono::steady_clock::time_point lastNormalReadActivityTime() const;

    // Queue read request for later completion
    void queueReadRequest(FileReadRequest&& request);

    // Queue a request for later execution.
    template<typename Request>
    auto queue(std::unique_lock<std::mutex> lock, Request&& request)
        -> std::enable_if_t<IsFileRequestV<Request>>;

    // Return an error if this request should be rejected.
    template<typename Request>
    auto reject(const Request& request) -> std::enable_if_t<IsFileRequestV<Request>, FileResult>;

    // Is the file's content clean but not yet verified?
    bool unverified() const;

    // Execute a request that requires the file's content to be verified first.
    //
    // The content is verified before the request is queued, so that the
    // verification overlaps whatever is executing. Should the request find the
    // content unverified when it executes, it completes with FILE_UNVERIFIED
    // and is verified and queued again, a bounded number of times.
    template<typename Request>
    auto executeVerified(Request request) -> std::enable_if_t<IsFileRequestV<Request>>;

    // One attempt at verifying the file's content and executing a request.
    template<typename Verifying>
    void executeVerifiedAttempt(std::shared_ptr<Verifying> verifying);

    // Remove zero or more ranges from the database.
    void removeRanges(const FileRange& range, common::Transaction& transaction);

    // Returns a destructor that will schedule this file for flushing.
    ScopedDestructor scopedScheduleFlush();

    // Mark the file as removed.
    FileResult setRemoved();

    // Decrease this file's size.
    auto shrink(const FileTruncateRequest& request)
        -> std::pair<std::unique_lock<std::recursive_mutex>, std::int64_t>;

    // Update this file's access time in the database.
    void updateAccessTime(std::int64_t accessed, common::Transaction& transaction);

    // Update this file's access time in the database if at least interval has elapsed.
    void bumpAccessTime(std::chrono::seconds interval);

    // Update this file's access and modification time in the database.
    void updateAccessAndModificationTimes(std::int64_t accessed,
                                          std::int64_t modified,
                                          common::Transaction& transaction);

    // Update last normal read activity time, used for cancel unused downloads for normal reads
    void touchNormalReadActivity();

    // Called after a range has been written to disk.
    //
    // When modified is provided, the file's size and access/modification
    // times are persisted with a single combined UPDATE rather than a
    // separate updateSize() and updateAccessAndModificationTimes() pair.
    FileRange updateRangeInDatabase(FileRange range,
                                    common::Transaction& transaction,
                                    std::optional<std::int64_t> modified = std::nullopt);

    // Called after a range has been written to disk.
    void updateRangeInMemory(const FileRange range);

    // Update the file's sizes in the database.
    void updateSize(std::uint64_t size, common::Transaction& transaction);

    // Nonthrowing convenience specialization of the above.
    FileResult updateSize(std::uint64_t size);

    // Update the file's sizes and access/modification times in a single
    // UPDATE (both touch the same files row).
    void updateSizeAndTime(std::int64_t accessed,
                           std::int64_t modified,
                           std::uint64_t size,
                           common::Transaction& transaction);

    // Update the file's verification state in the database.
    void updateVerified(bool verified, common::Transaction& transaction);

    // Remember that this file's content has been verified.
    void markVerified();

    // Logs instance lifetime.
    common::InstanceLogger<FileContext> mInstanceLogger;

    // Keep our service alive until we're dead.
    common::Activity mActivity;

    // Wraps mFile and unifies logic.
    FileBufferPtr mBuffer;

    // Count current user callback chained depth, each thread has one instance
    static thread_local unsigned short mCallbackDepth;

    // Tracks what ranges are currently being downloaded.
    struct
    {
        // For large streaming transfers.
        DownloadCategory mLarge;

        // For nonstreaming transfers.
        DownloadCategory mNormal;

        // For small streaming transfers.
        DownloadCategory mSmall;
    } mDownloadCategories;

    // How we get and set our file's attributes.
    FileInfoContextPtr mInfo;

    // Tracks any fetch in progress.
    FetchContextPtr mFetchContext;

    // Serializes access to mFetchContext.
    std::recursive_mutex mFetchContextLock;

    // The file storing our data.
    FileAccessPtr mFile;

    // Tracks any flush in progress.
    FlushContextPtr mFlushContext;

    // Serializes access to mFlushContext.
    std::recursive_mutex mFlushContextLock;

    // The file's decryption key, IV and authentication tokens.
    const std::optional<common::NodeKeyData> mKeyData;

    // Serializes access to mDownloading, mOnDisk and mPendingReadRequests.
    mutable std::recursive_mutex mLock;

    // What ranges are present on disk?
    FileRangeSet mOnDisk;

    // Read requests pending completion.
    FileReadRequestSet mPendingReadRequests;

    // Task pinning this context in memory, if any.
    common::Task mPinTask;

    // Serializes access to mPinTask.
    std::recursive_mutex mPinTaskLock;

    // Tracks whether any reads or writes are in progress.
    FileReadWriteState mReadWriteState;

    // Tracks normal reads activity time since epoch, used for cancel unused downloads for normal
    // reads Practically, duration can be used as type of Atomic
    std::atomic<std::chrono::steady_clock::duration> mLastNormalReadActivityTime;

    // Tracks any reclaim in progress.
    ReclaimContextPtr mReclaimContext;

    // Serializes access to mReclaimContext.
    std::mutex mReclaimContextLock;

    // Tracks pending requests.
    FileRequestList mRequests;

    // Serializes access to mRequests.
    mutable std::mutex mRequestsLock;

    // Tracks any verification in progress.
    VerifyContextPtr mVerifyContext;

    // Serializes access to mVerifyContext.
    std::recursive_mutex mVerifyContextLock;

    // The service that manages this context.
    FileServiceContext& mService;

    // Keeps us alive until all of our downloads have completed.
    common::ActivityMonitor mDownloadMonitor;

    // Keeps us alive until all non-download operations have completed.
    common::ActivityMonitor mMonitor;

public:
    FileContext(common::Activity activity,
                FileAccessPtr file,
                FileInfoContextPtr info,
                std::optional<common::NodeKeyData> keyData,
                FileRangeSet ranges,
                FileServiceContext& service);

    ~FileContext();

    // Append data to the end of this file.
    void append(FileContextPtr context, FileAppendRequest request);

    // Cancel any verification that's currently in progress.
    //
    // Requests waiting on the verification complete with FILE_CANCELLED.
    void cancelVerifyInProgress();

    // Duplicate OS file descriptor of storage file, return an unset AutoFileHandle on errors
    AutoFileHandle dupFileDescriptor();

    // What ranges are currently being downloaded?
    FileRangeVector downloading() const;

    // Fetch all of this file's data from the cloud.
    void fetch(FileContextPtr context, FileFetchRequest request);

    // Wait until all fetches in progress have completed.
    void fetchBarrier(FileFetchBarrierCallback callback, FileContextPtr context);

    // Flush this file's local modifications to the cloud.
    void flush(FileContextPtr context, FileFlushRequest request);

    // Retrieve information about this file.
    FileInfo info() const;

    // Pin this context in memory for a specified period of time.
    template<typename Rep, typename Duration>
    void pinFor(FileContextPtr context, std::chrono::duration<Rep, Duration> period)
    {
        pinUntil(std::move(context), std::chrono::steady_clock::now() + period);
    }

    // Pin this context in memory until the specified time.
    void pinUntil(FileContextPtr context, std::chrono::steady_clock::time_point when);

    // Return a copy of the service's current options.
    ServiceOptions serviceOptions() const;

    // What ranges of this file are currently in storage?
    FileRangeVector ranges() const;

    // Read data from this file.
    void read(FileContextPtr context, FileReadRequest request);

    // Reclaim this file's storage.
    void reclaim(FileReclaimCallback callback, FileContextPtr context);

    // Remove this file.
    void remove(FileContextPtr context, FileStructureUniqueLock& lock, FileRemoveRequest request);

    void remove(FileContextPtr context, FileRemoveRequest request);

    // Check if this file has been removed.
    bool removed() const;

    // Update the file's modification time.
    void touch(FileContextPtr context, FileTouchRequest request);

    // Truncate this file to a specified size.
    void truncate(FileContextPtr context, FileTruncateRequest request);

    // Write data to this file.
    void write(FileContextPtr context, FileWriteRequest request);
}; // FileContext

} // file_service
} // mega
