#pragma once

#include <type_traits>

namespace mega
{
namespace file_service
{

enum FileTouchFlag : unsigned int
{
    // Make sure the file's content has been verified against the MAC stored
    // in the file's node key before the touch executes, fetching and
    // verifying it first if necessary.
    //
    // A touched file is flushed by uploading its content, so verifying it
    // here keeps unverified content from being uploaded as a new version and
    // reports a failed verification to the caller rather than to nobody.
    //
    // See FILE_READ_FLAG_VERIFY.
    FILE_TOUCH_FLAG_VERIFY = 1
}; // FileTouchFlag

using FileTouchFlags = std::underlying_type_t<FileTouchFlag>;

} // file_service
} // mega
