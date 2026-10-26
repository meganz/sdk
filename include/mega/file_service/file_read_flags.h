#pragma once

#include <type_traits>

namespace mega
{
namespace file_service
{

enum FileReadFlag : unsigned int
{
    // Make sure the file's content has been verified against the MAC stored
    // in the file's node key before the read executes, fetching and
    // verifying it first if necessary.
    //
    // The check is made when the read executes, under the read's own lock,
    // so content discarded between a verified fetch and the read (say by a
    // reclaim) is fetched and verified again rather than streamed unverified.
    //
    // Files with unflushed local modifications can't be verified and are
    // read as they are. If the content can't be verified the read fails
    // with the verification's result: FILE_INTEGRITY_FAILURE on a mismatch.
    FILE_READ_FLAG_VERIFY = 1
}; // FileReadFlag

using FileReadFlags = std::underlying_type_t<FileReadFlag>;

} // file_service
} // mega
