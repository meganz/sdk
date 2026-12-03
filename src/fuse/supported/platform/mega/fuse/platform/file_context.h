#pragma once

#include <mega/common/error_or_forward.h>
#include <mega/file_service/file.h>
#include <mega/file_service/file_result_forward.h>
#include <mega/fuse/common/file_inode_forward.h>
#include <mega/fuse/common/file_open_flag_forward.h>
#include <mega/fuse/common/ref.h>
#include <mega/fuse/platform/context.h>
#include <mega/fuse/platform/file_context_forward.h>
#include <mega/types.h>

#include <functional>

namespace mega
{
namespace fuse
{
namespace platform
{

class FileContext: public Context
{
    // Must the file's content be verified before it's accessed?
    //
    // True when the mount is in integrity mode or the file's name suggests
    // it's an executable. The file service performs the verification when
    // the request executes, so it needs no separate step here.
    bool requiresVerification() const;

    // How we actually perform IO operations.
    file_service::File mFile;

    // Controls how we perform IO.
    FileOpenFlags mFlags;

    // What inode is this context associated with?
    FileInodeRef mInode;

    // Does this file's name suggest it's an executable?
    //
    // Executables are always accessed in integrity mode.
    bool mVerifiedByName;

public:
    FileContext(fuse::Mount& mount,
                file_service::File file,
                FileOpenFlags flags,
                FileInodeRef inode);

    ~FileContext();

    // Append data to the end of the file.
    void append(std::function<void(common::ErrorOr<std::size_t>)> callback,
                const void* data,
                m_off_t length);

    common::ErrorOr<std::size_t> append(const void* data, m_off_t length);

    // Check if this context represents a file.
    FileContext* file() override;

    // Flush any modifications to the cloud.
    void flush(std::function<void(Error)> callback);

    Error flush();

    // What inode does this context represent?
    InodeRef inode() const override;

    // Read data from the file.
    void read(std::function<void(common::ErrorOr<std::string>)> callback,
              m_off_t offset,
              unsigned int size);

    common::ErrorOr<std::string> read(m_off_t offset, unsigned int size);

    // Update the file's modification time.
    void touch(std::function<void(Error)> callback, m_time_t modified);

    Error touch(m_time_t modified);

    // Truncate the file to a specific size.
    //
    // When noGrow is true the file is truncated if and only if it is larger
    // than size. This represents Windows' notion of a file's allocation
    // size, which must never extend the file itself.
    void truncate(std::function<void(Error)> callback, m_off_t size, bool noGrow);

    Error truncate(m_off_t size, bool noGrow);

    // Write data to the file.
    void write(std::function<void(common::ErrorOr<std::size_t>)> callback,
               const void* data,
               m_off_t length,
               m_off_t offset,
               bool noGrow);

    common::ErrorOr<std::size_t>
        write(const void* data, m_off_t length, m_off_t offset, bool noGrow);
}; // FileContext

} // platform
} // fuse
} // mega
