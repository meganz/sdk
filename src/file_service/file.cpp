#include <mega/file_service/application_data.h>
#include <mega/file_service/file.h>
#include <mega/file_service/file_append_request.h>
#include <mega/file_service/file_context.h>
#include <mega/file_service/file_fetch_request.h>
#include <mega/file_service/file_flush_request.h>
#include <mega/file_service/file_info.h>
#include <mega/file_service/file_range.h>
#include <mega/file_service/file_read_request.h>
#include <mega/file_service/file_read_result.h>
#include <mega/file_service/file_remove_request.h>
#include <mega/file_service/file_result.h>
#include <mega/file_service/file_result_or.h>
#include <mega/file_service/file_service_context_badge.h>
#include <mega/file_service/file_service_options.h>
#include <mega/file_service/file_touch_request.h>
#include <mega/file_service/file_truncate_request.h>
#include <mega/file_service/file_truncate_result.h>
#include <mega/file_service/file_write_request.h>
#include <mega/file_service/logger.h>
#include <mega/file_service/source.h>

#include <utility>

namespace mega
{
namespace file_service
{

File::File(FileServiceContextBadge, FileContextPtr context):
    mInstanceLogger("File", *this, logger()),
    mContext(std::move(context))
{}

File::File(const File& other):
    mInstanceLogger("File", *this, logger()),
    mContext(other.mContext)
{}

File::File(File&& other):
    mInstanceLogger("File", *this, logger()),
    mContext(std::exchange(other.mContext, nullptr))
{}

File::~File()
{
    // File has no context to pin in memory.
    if (!mContext)
        return;

    // Convenience.
    auto options = mContext->serviceOptions();

    // Pin the context in memory for a time.
    mContext->pinFor(mContext, options.mFileContextReleaseDelay);
}

File& File::operator=(const File& rhs)
{
    if (this != &rhs)
        mContext = rhs.mContext;

    return *this;
}

File& File::operator=(File&& rhs)
{
    using std::swap;

    if (this != &rhs)
        swap(mContext, rhs.mContext);

    return *this;
}

void File::append(const ApplicationData& applicationData,
                  const void* buffer,
                  FileAppendCallback callback,
                  FileAppendFlags flags,
                  std::uint64_t length)
{
    assert(buffer || !length);
    assert(callback);
    assert(mContext);

    return mContext->append(
        mContext,
        FileAppendRequest{applicationData, buffer, std::move(callback), length, flags});
}

FileRangeVector File::downloading() const
{
    assert(mContext);

    return mContext->downloading();
}

AutoFileHandle File::dupFileDescriptor()
{
    assert(mContext);

    return mContext->dupFileDescriptor();
}

void File::fetch(FileFetchCallback callback, FileFetchFlags flags)
{
    assert(callback);
    assert(mContext);

    FileFetchRequest request{std::move(callback)};

    request.mFlags = flags;

    mContext->fetch(mContext, std::move(request));
}

void File::fetchBarrier(FileFetchBarrierCallback callback)
{
    assert(callback);
    assert(mContext);

    mContext->fetchBarrier(std::move(callback), mContext);
}

void File::flush(FileFlushCallback callback, bool cancelOnWrite)
{
    assert(callback);
    assert(mContext);

    return mContext->flush(mContext, FileFlushRequest{std::move(callback), cancelOnWrite});
}

FileInfo File::info() const
{
    assert(mContext);

    return mContext->info();
}

FileRangeVector File::ranges() const
{
    assert(mContext);

    return mContext->ranges();
}

void File::read(FileReadCallback callback,
                FileReadFlags flags,
                std::uint64_t offset,
                std::uint64_t length,
                ReadTag tag)
{
    assert(callback);
    assert(mContext);

    read(std::move(callback), flags, FileRange(offset, offset + length), tag);
}

void File::read(FileReadCallback callback, FileReadFlags flags, const FileRange& range, ReadTag tag)
{
    assert(callback);
    assert(mContext);

    mContext->read(mContext, FileReadRequest{std::move(callback), range, tag, flags});
}

void File::reclaim(FileReclaimCallback callback)
{
    assert(callback);
    assert(mContext);

    mContext->reclaim(std::move(callback), mContext);
}

void File::remove(FileRemoveCallback callback, FileStructureUniqueLock& lock, bool serviceOnly)
{
    assert(callback);
    assert(mContext);

    mContext->remove(mContext, lock, FileRemoveRequest{std::move(callback), serviceOnly});
}

void File::remove(FileRemoveCallback callback, bool serviceOnly)
{
    assert(callback);
    assert(mContext);

    mContext->remove(mContext, FileRemoveRequest{std::move(callback), serviceOnly});
}

void File::touch(const ApplicationData& applicationData,
                 FileTouchCallback callback,
                 FileTouchFlags flags,
                 std::int64_t modified)
{
    assert(callback);
    assert(mContext);

    mContext->touch(mContext,
                    FileTouchRequest{applicationData, std::move(callback), modified, flags});
}

void File::truncate(const ApplicationData& applicationData,
                    FileTruncateCallback callback,
                    FileTruncateFlags flags,
                    std::uint64_t newSize)
{
    assert(callback);
    assert(mContext);

    mContext->truncate(mContext,
                       FileTruncateRequest{applicationData, std::move(callback), flags, newSize});
}

void File::write(const ApplicationData& applicationData,
                 const void* buffer,
                 FileWriteCallback callback,
                 FileWriteFlags flags,
                 std::uint64_t offset,
                 std::uint64_t length)
{
    write(applicationData, buffer, std::move(callback), flags, FileRange(offset, offset + length));
}

void File::write(const ApplicationData& applicationData,
                 const void* buffer,
                 FileWriteCallback callback,
                 FileWriteFlags flags,
                 const FileRange& range)
{
    assert(buffer || range.mEnd - range.mBegin == 0);
    assert(callback);
    assert(mContext);

    mContext->write(mContext,
                    FileWriteRequest{applicationData, buffer, std::move(callback), flags, range});
}

} // file_service
} // mega
