#pragma once

#include <type_traits>

namespace mega
{
namespace file_service
{

enum FileAppendFlag : unsigned int
{
    // Make sure the file's content has been verified against the MAC stored
    // in the file's node key before the append executes, fetching and
    // verifying it first if necessary.
    //
    // See FILE_READ_FLAG_VERIFY.
    FILE_APPEND_FLAG_VERIFY = 1
}; // FileAppendFlag

using FileAppendFlags = std::underlying_type_t<FileAppendFlag>;

} // file_service
} // mega
