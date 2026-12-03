#pragma once

#include <mega/file_service/application_data.h>
#include <mega/file_service/file_callbacks.h>
#include <mega/file_service/file_request_tags.h>
#include <mega/file_service/file_touch_flags.h>
#include <mega/file_service/file_touch_request_forward.h>

#include <cstdint>

namespace mega
{
namespace file_service
{

struct FileTouchRequest
{
    // What kind of request is this?
    using Type = FileWriteRequestTag;

    // This request's human readable name.
    static const char* name()
    {
        return "touch";
    }

    // Application-specific data associated with this request.
    ApplicationData mApplicationData;

    // Who should we call when the file's modification time has been updated?
    FileTouchCallback mCallback;

    // What should we set the file's modification time to?
    std::int64_t mModified;

    // Flags controlling this touch's behavior.
    FileTouchFlags mFlags{0};
}; // FileTouchRequest

} // file_service
} // mega
