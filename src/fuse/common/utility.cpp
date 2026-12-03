#include <mega/fuse/common/utility.h>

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
        ".appinstaller",
        ".application",
        ".appref-ms",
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
        ".inf",
        ".ins",
        ".inx",
        ".iso",
        ".isu",
        ".job",
        ".js",
        ".jse",
        ".library-ms",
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
        ".ps1xml",
        ".psc1",
        ".psd1",
        ".psm1",
        ".pyd",
        ".reg",
        ".rgs",
        ".scf",
        ".scr",
        ".sct",
        ".searchconnector-ms",
        ".settingcontent-ms",
        ".shb",
        ".shs",
        ".sys",
        ".u3p",
        ".url",
        ".vb",
        ".vbe",
        ".vbs",
        ".vbscript",
        ".vhd",
        ".vhdx",
        ".vsix",
        ".vsto",
        ".ws",
        ".wsb",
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
        ".ko",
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
        ".applescript",
        ".command",
        ".dmg",
        ".dylib",
        ".mobileconfig",
        ".osx",
        ".pkg",
        ".scpt",
        ".terminal",
        ".tool",
        // Mobile.
        ".aab",
        ".apk",
        ".dex",
        ".ipa",
        ".xapk",
        // Browser extensions.
        ".crx",
        ".xpi",
        // Interpreted scripts and bytecode.
        ".awk",
        ".cgi",
        ".cjs",
        ".class",
        ".coffee",
        ".fcgi",
        ".groovy",
        ".gvy",
        ".jar",
        ".jnlp",
        ".lua",
        ".mjs",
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
        ".accdb",
        ".accde",
        ".chm",
        ".docm",
        ".dotm",
        ".iqy",
        ".mdb",
        ".mde",
        ".one",
        ".onepkg",
        ".pdf",
        ".potm",
        ".ppa",
        ".ppam",
        ".ppsm",
        ".pptm",
        ".sldm",
        ".slk",
        ".xla",
        ".xlam",
        ".xll",
        ".xlsb",
        ".xlsm",
        ".xltm",
    }; // extensions

    // Locate the name's extension. We don't use extensionOf(...) as it
    // rejects extensions containing a hyphen, such as ".settingcontent-ms".
    auto dot = name.find_last_of('.');

    // Name has no extension.
    if (dot == name.npos)
        return false;

    // Extract the extension, lowercased.
    std::string extension;

    extension.reserve(name.size() - dot);

    for (auto i = dot; i < name.size(); ++i)
    {
        auto character = name[i];

        // Lowercase ASCII only: std::tolower depends on the locale.
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');

        extension.push_back(character);
    }

    // Does the extension look like it belongs to an executable?
    return extensions.count(extension) > 0;
}

} // fuse
} // mega
