#pragma once

#include <mega/fuse/platform/library.h>
#include <mega/fuse/platform/request_forward.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

namespace mega
{
namespace fuse
{
namespace platform
{

class Request
{
    template<typename T>
    void reply(T&& responder);

    const fuse_req_t mRequest;

    // Shared by all copies of this request. libfuse frees the request
    // after the first reply so we must never reply more than once.
    std::shared_ptr<std::atomic<bool>> mReplied;

public:
    explicit Request(fuse_req_t request);

    fuse_req_t get() const;

    gid_t group() const;

    uid_t owner() const;

    pid_t process() const;

    // Has any copy of this request replied to the kernel?
    bool replied() const;

    void replyAttributes(const struct statvfs& attributes);

    void replyAttributes(const struct stat& attributes, double timeout);

    void replyBuffer(const std::string& buffer);

    void replyEntry(const struct fuse_entry_param& entry);

    void replyError(int error);

    void replyNone();

    void replyOk();

    void replyOpen(const fuse_file_info& info);

    void replyWritten(std::size_t numBytes);
}; // Request

} // platform
} // fuse
} // mega
