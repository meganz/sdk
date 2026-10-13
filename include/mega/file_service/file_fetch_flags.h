#pragma once

#include <type_traits>

namespace mega
{
namespace file_service
{

enum FileFetchFlag : unsigned int
{
    // Once all of the file's content is present locally, verify that
    // content's MAC against the MAC stored in the file's node key.
    //
    // The fetch fails with FILE_INTEGRITY_FAILURE if they don't match.
    //
    // Files with unflushed local modifications are never verified: their
    // content no longer matches the node's and this flag is ignored.
    FILE_FETCH_FLAG_VERIFY = 1
}; // FileFetchFlag

using FileFetchFlags = std::underlying_type_t<FileFetchFlag>;

} // file_service
} // mega
