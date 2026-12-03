#pragma once

#include <type_traits>

namespace mega
{
namespace file_service
{

enum FileWriteFlag : unsigned int
{
    FILE_WRITE_FLAG_NO_GROW = 1,

    // Make sure the file's content has been verified against the MAC stored
    // in the file's node key before the write executes, fetching and
    // verifying it first if necessary.
    //
    // See FILE_READ_FLAG_VERIFY.
    FILE_WRITE_FLAG_VERIFY = 2
}; // FileWriteFlag

using FileWriteFlags = std::underlying_type_t<FileWriteFlag>;

} // file_service
} // mega
