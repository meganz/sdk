#include <mega/fuse/common/utility.h>
#include <mega/utils.h>

#include <set>

namespace mega
{
namespace fuse
{

bool isExecutableName(const std::string& name)
{
    // Lowercase extensions (including the leading dot) we treat as executable.
    static const std::set<std::string> extensions = {
        // Windows.
        ".application",
        ".appx",
        ".appxbundle",
        ".bat",
        ".btm",
        ".cmd",
        ".com",
        ".cpl",
        ".diagcab",
        ".dll",
        ".drv",
        ".efi",
        ".exe",
        ".gadget",
        ".hta",
        ".ins",
        ".inx",
        ".isu",
        ".job",
        ".js",
        ".jse",
        ".lnk",
        ".msc",
        ".msi",
        ".msix",
        ".msixbundle",
        ".msp",
        ".mst",
        ".msu",
        ".ocx",
        ".paf",
        ".pif",
        ".ps1",
        ".psd1",
        ".psm1",
        ".pyd",
        ".reg",
        ".rgs",
        ".scr",
        ".sct",
        ".shb",
        ".shs",
        ".sys",
        ".u3p",
        ".vb",
        ".vbe",
        ".vbs",
        ".vbscript",
        ".ws",
        ".wsc",
        ".wsf",
        ".wsh",
        ".xbap",
        // Unix.
        ".appimage",
        ".bash",
        ".bin",
        ".csh",
        ".deb",
        ".desktop",
        ".elf",
        ".fish",
        ".flatpak",
        ".ksh",
        ".out",
        ".rpm",
        ".run",
        ".sh",
        ".snap",
        ".so",
        ".tcsh",
        ".zsh",
        // macOS.
        ".action",
        ".app",
        ".applescript",
        ".command",
        ".dmg",
        ".dylib",
        ".mpkg",
        ".osx",
        ".pkg",
        ".scpt",
        ".scptd",
        ".tool",
        ".workflow",
        // Mobile.
        ".aab",
        ".apk",
        ".dex",
        ".ipa",
        ".xapk",
        // Interpreted scripts and bytecode.
        ".awk",
        ".cgi",
        ".class",
        ".coffee",
        ".fcgi",
        ".groovy",
        ".gvy",
        ".jar",
        ".lua",
        ".php",
        ".php3",
        ".php4",
        ".php5",
        ".phtml",
        ".pl",
        ".pm",
        ".py",
        ".pyc",
        ".pyo",
        ".pyw",
        ".pyz",
        ".r",
        ".rb",
        ".rbw",
        ".tcl",
        ".tk",
        // Documents whose readers run embedded code.
        ".docm",
        ".pdf",
        ".pptm",
        ".xlsm",
    }; // extensions

    // Try and extract the name's extension.
    std::string extension;

    // Name has no usable extension.
    if (!extensionOf(name, extension))
        return false;

    // Does the extension look like it belongs to an executable?
    return extensions.count(extension) > 0;
}

} // fuse
} // mega
