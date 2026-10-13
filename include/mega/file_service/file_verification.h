#pragma once

namespace mega
{
namespace file_service
{

// Describes whether a file's local content has been verified against the
// MAC stored in its node key.
enum class FileVerification : unsigned int
{
    // The file's content hasn't been verified.
    UNVERIFIED,

    // The file's content matches its node's MAC.
    VERIFIED
}; // FileVerification

} // file_service
} // mega
