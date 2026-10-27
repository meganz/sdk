#pragma once

#include <string>

namespace mega
{
namespace fuse
{

// Does name look like it denotes an executable file?
//
// MEGA stores no permission bits and FUSE never grants execute permission,
// so this is a heuristic based purely on the file's extension. It is used to
// force integrity mode for content a user is likely to run rather than
// merely view.
//
// The list is deliberately broad: native executables, installers, packages,
// libraries, shell and interpreted scripts for every platform MEGA runs on,
// and documents such as PDFs and macro-enabled Office files whose readers
// run code embedded in them.
// Extensionless binaries (as is common for ELF or Mach-O executables) can't
// be detected by name.
bool isExecutableName(const std::string& name);

} // fuse
} // mega
