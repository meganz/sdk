/**
 * @file tests/unit/fuse/utility_test.cpp
 * @brief Unit tests for FUSE's name-based executable heuristic.
 */

#include <gtest/gtest.h>
#include <mega/fuse/common/utility.h>

using mega::fuse::isExecutableName;

TEST(FuseUtility, isExecutableNameMatchesKnownExtensions)
{
    EXPECT_TRUE(isExecutableName("setup.exe"));
    EXPECT_TRUE(isExecutableName("installer.msi"));
    EXPECT_TRUE(isExecutableName("script.bat"));
    EXPECT_TRUE(isExecutableName("script.cmd"));
    EXPECT_TRUE(isExecutableName("script.ps1"));
    EXPECT_TRUE(isExecutableName("library.dll"));
    EXPECT_TRUE(isExecutableName("tool.sh"));
    EXPECT_TRUE(isExecutableName("tool.run"));
    EXPECT_TRUE(isExecutableName("tool.appimage"));
    EXPECT_TRUE(isExecutableName("package.deb"));
    EXPECT_TRUE(isExecutableName("package.rpm"));
    EXPECT_TRUE(isExecutableName("image.dmg"));
    EXPECT_TRUE(isExecutableName("installer.pkg"));
    EXPECT_TRUE(isExecutableName("app.apk"));
    EXPECT_TRUE(isExecutableName("app.jar"));
    EXPECT_TRUE(isExecutableName("app.ipa"));
    EXPECT_TRUE(isExecutableName("firmware.efi"));
    EXPECT_TRUE(isExecutableName("launcher.desktop"));
    EXPECT_TRUE(isExecutableName("module.psm1"));
}

TEST(FuseUtility, isExecutableNameMatchesScripts)
{
    EXPECT_TRUE(isExecutableName("script.py"));
    EXPECT_TRUE(isExecutableName("module.pyc"));
    EXPECT_TRUE(isExecutableName("script.pl"));
    EXPECT_TRUE(isExecutableName("script.rb"));
    EXPECT_TRUE(isExecutableName("page.php"));
    EXPECT_TRUE(isExecutableName("script.lua"));
    EXPECT_TRUE(isExecutableName("script.tcl"));
    EXPECT_TRUE(isExecutableName("analysis.r"));
    EXPECT_TRUE(isExecutableName("Main.class"));
}

TEST(FuseUtility, isExecutableNameMatchesDocumentsRunningCode)
{
    EXPECT_TRUE(isExecutableName("document.pdf"));
    EXPECT_TRUE(isExecutableName("Report.PDF"));
    EXPECT_TRUE(isExecutableName("letter.docm"));
    EXPECT_TRUE(isExecutableName("budget.xlsm"));
    EXPECT_TRUE(isExecutableName("slides.pptm"));
}

TEST(FuseUtility, isExecutableNameMatchesMacroEnabledOfficeFiles)
{
    EXPECT_TRUE(isExecutableName("letter.dotm"));
    EXPECT_TRUE(isExecutableName("budget.xltm"));
    EXPECT_TRUE(isExecutableName("slides.potm"));
    EXPECT_TRUE(isExecutableName("show.ppsm"));
    EXPECT_TRUE(isExecutableName("slide.sldm"));
    EXPECT_TRUE(isExecutableName("tools.xlam"));
    EXPECT_TRUE(isExecutableName("tools.ppam"));
    EXPECT_TRUE(isExecutableName("tools.xll"));
    EXPECT_TRUE(isExecutableName("sheet.slk"));
    EXPECT_TRUE(isExecutableName("query.iqy"));
    EXPECT_TRUE(isExecutableName("manual.chm"));
}

TEST(FuseUtility, isExecutableNameMatchesShortcutsAndInstallers)
{
    EXPECT_TRUE(isExecutableName("link.url"));
    EXPECT_TRUE(isExecutableName("explorer.scf"));
    EXPECT_TRUE(isExecutableName("setup.inf"));
    EXPECT_TRUE(isExecutableName("app.appinstaller"));
    EXPECT_TRUE(isExecutableName("addin.vsto"));
    EXPECT_TRUE(isExecutableName("extension.vsix"));
    EXPECT_TRUE(isExecutableName("sandbox.wsb"));
    EXPECT_TRUE(isExecutableName("types.ps1xml"));
    EXPECT_TRUE(isExecutableName("console.psc1"));
    EXPECT_TRUE(isExecutableName("app.jnlp"));
    EXPECT_TRUE(isExecutableName("module.mjs"));
    EXPECT_TRUE(isExecutableName("module.cjs"));
    EXPECT_TRUE(isExecutableName("driver.ko"));
    EXPECT_TRUE(isExecutableName("profile.mobileconfig"));
    EXPECT_TRUE(isExecutableName("settings.terminal"));
    EXPECT_TRUE(isExecutableName("extension.crx"));
    EXPECT_TRUE(isExecutableName("extension.xpi"));
}

TEST(FuseUtility, isExecutableNameMatchesHyphenatedExtensions)
{
    EXPECT_TRUE(isExecutableName("app.appref-ms"));
    EXPECT_TRUE(isExecutableName("Music.library-ms"));
    EXPECT_TRUE(isExecutableName("search.searchConnector-ms"));
    EXPECT_TRUE(isExecutableName("panel.SettingContent-ms"));
}

TEST(FuseUtility, isExecutableNameMatchesLegacyAddInsNotebooksAndDatabases)
{
    EXPECT_TRUE(isExecutableName("tools.xla"));
    EXPECT_TRUE(isExecutableName("tools.ppa"));
    EXPECT_TRUE(isExecutableName("budget.xlsb"));
    EXPECT_TRUE(isExecutableName("notes.one"));
    EXPECT_TRUE(isExecutableName("notes.onepkg"));
    EXPECT_TRUE(isExecutableName("records.accdb"));
    EXPECT_TRUE(isExecutableName("records.accde"));
    EXPECT_TRUE(isExecutableName("records.mdb"));
    EXPECT_TRUE(isExecutableName("records.mde"));
}

TEST(FuseUtility, isExecutableNameMatchesDiskImages)
{
    EXPECT_TRUE(isExecutableName("disc.iso"));
    EXPECT_TRUE(isExecutableName("disk.vhd"));
    EXPECT_TRUE(isExecutableName("disk.vhdx"));
}

TEST(FuseUtility, isExecutableNameIgnoresCase)
{
    EXPECT_TRUE(isExecutableName("Setup.EXE"));
    EXPECT_TRUE(isExecutableName("Tool.AppImage"));
    EXPECT_TRUE(isExecutableName("SCRIPT.Sh"));
}

TEST(FuseUtility, isExecutableNameUsesLastExtension)
{
    EXPECT_TRUE(isExecutableName("backup.mp4.exe"));
    EXPECT_FALSE(isExecutableName("video.exe.mp4"));
    EXPECT_FALSE(isExecutableName("archive.tar.gz"));
}

TEST(FuseUtility, isExecutableNameRejectsOtherNames)
{
    EXPECT_FALSE(isExecutableName("notes.txt"));
    EXPECT_FALSE(isExecutableName("movie.mp4"));
    EXPECT_FALSE(isExecutableName("photo.jpg"));
    EXPECT_FALSE(isExecutableName("archive.zip"));
    EXPECT_FALSE(isExecutableName("source.cpp"));
    EXPECT_FALSE(isExecutableName("stream.ts"));
}

TEST(FuseUtility, isExecutableNameRejectsNamesWithoutExtension)
{
    EXPECT_FALSE(isExecutableName(""));
    EXPECT_FALSE(isExecutableName("README"));
    EXPECT_FALSE(isExecutableName("a.out."));
    EXPECT_FALSE(isExecutableName(".bashrc"));
    EXPECT_FALSE(isExecutableName("exe"));
}
