#pragma once

#include <mega/file_service/file_callbacks.h>
#include <mega/file_service/file_fetch_flags.h>
#include <mega/file_service/file_fetch_request_forward.h>
#include <mega/file_service/file_request_tags.h>
#include <mega/file_service/read_tag.h>

namespace mega
{
namespace file_service
{

struct FileFetchRequest
{
    // What kind of request is this?
    using Type = FileReadRequestTag;

    // This request's human readable name.
    static const char* name()
    {
        return "fetch";
    }

    // Who should we call when the fetch completes?
    FileFetchCallback mCallback;

    // Controls how the fetch behaves.
    FileFetchFlags mFlags = 0;

    // How should the fetch's internal reads be tagged?
    //
    // Internal use only: determines how missing content is downloaded.
    ReadTag mReadTag{StreamReadTag{false}};
}; // FileFetchRequest

} // file_service
} // mega
