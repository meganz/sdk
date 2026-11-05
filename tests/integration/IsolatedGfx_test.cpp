#include "integration/integration_test_utils.h"
#include "mega/gfx/isolatedprocess.h"
#include "mega/gfx/worker/client.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{

using FIBITMAPPtr = std::unique_ptr<FIBITMAP, decltype(&FreeImage_Unload)>;

FIBITMAPPtr load(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
#ifdef _WIN32
    return FIBITMAPPtr{FreeImage_LoadU(fif, image.c_str(), 0), &FreeImage_Unload};
#else
    return FIBITMAPPtr{FreeImage_Load(fif, image.c_str(), 0), &FreeImage_Unload};
#endif
}

bool isTransparency(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
    if (const auto dib = load(image, fif); dib)
    {
        return FreeImage_IsTransparent(dib.get()) == TRUE;
    }
    else
    {
        LOG_err << "Failed to load image";
        return false;
    }
}

// Get meta data tag count. -1 if there are errors
int getMetadataCount(const fs::path& image, FREE_IMAGE_FORMAT fif)
{
    if (const auto dib = load(image, fif); dib)
    {
        return static_cast<int>(FreeImage_GetMetadataCount(FIMD_EXIF_MAIN, dib.get()));
    }
    else
    {
        LOG_err << "Failed to load image";
        return -1;
    }
};

std::string thumbnailNameFor(const std::string& sourcePath)
{
    return fs::path(sourcePath).filename().string() + "-thumbnail.jpg";
}

std::string previewNameFor(const std::string& sourcePath)
{
    return fs::path(sourcePath).filename().string() + "-preview.jpg";
}
}

class SdkTestIsolatedGfx: public SdkTest
{
protected:
    void SetUp() override;

    void TearDown() override;

    static constexpr const char* SNC_2462_TIFF = "gfx-processing-crash/SNC-2462__17D1439.tif";

    static constexpr const char* INVALID_IMAGE = "invalid.jpg";

    static constexpr const char* GOOD_IMAGE = "logo.png";

    static constexpr const char* TRANSPARENCY_IMAGE = "transparency.png";

    static constexpr const char* ORIENTATION_IMAGE = "orientation.jpg";

    // Known-good video, reused from sdk_test_sync_upload_operations_test.cpp's
    // MultimediaFileUpload so the expected properties below stay in sync with that test.
    static constexpr const char* GOOD_VIDEO = "sample_video.mp4";
    static constexpr int GOOD_VIDEO_DURATION_SECS = 5;
    static constexpr int GOOD_VIDEO_HEIGHT_PX = 360;
    static constexpr int GOOD_VIDEO_WIDTH_PX = 640;

    // TODO: no known MediaInfoLib crash reproducer is checked into artifactory yet. Source one -
    // e.g. from whoever debugged the crashes discussed for this feature - and upload it as
    // test-data/gfx-processing-crash/<name>, then point this at it. Until then
    // MediaInfoContinueSuccessfullyAfterCrash below is written and structured, but its crash step
    // cannot actually crash the worker.
    static constexpr const char* CRASH_VIDEO = "test-data/gfx-processing-crash/CHANGEME.mp4";
};

void SdkTestIsolatedGfx::SetUp()
{
    SdkTest::SetUp();

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
}

void SdkTestIsolatedGfx::TearDown()
{
    SdkTest::TearDown();
}

/*
 * Acceptance for the gfx pipeline. Thumbnail and preview results must match
 * expectSuccess. A true entry must produce both images. A false entry must fail
 * both calls without taking down the gfx worker.
 *
 * The list holds images that are known to be tricky. Valid samples used to crash
 * the gfx process and must keep decoding. Invalid samples must be rejected cleanly
 * after a parser fix. The good baseline image also proves the happy path works.
 */
TEST_F(SdkTestIsolatedGfx, GfxProcessesImagesSuccessfully)
{
    LOG_info << "___TEST GfxProcessesImagesSuccessfully";

    struct Image
    {
        std::string remotePath;
        bool expectSuccess;
    };

    // clang-format off
    //
    // Every entry is tagged [PF]:
    //   P the overlay ships a patch for it
    //   F artifactory has a sample file that reproduces it
    //   a blank means that letter does not apply
    //
    // Each line ends one of three ways:
    //   file added     ASAN aborts on the sample so it guards the fix
    //   patched only   the fix ships but IsolatedGfx cannot see the bug, so no file
    //   skipped        no fix is needed here, with the reason why
    //
    // Top CVSS CVEs:
    //  [PF]  1. CVE-2024-31570 XPM sprintf overflow. ASAN aborts on the sample so a file is added.
    //  [PF]  2. CVE-2025-70968 TARGA loadRLE use after free. ASAN aborts on the sample so a file is added.
    //  [PF]  3. CVE-2020-24292 ICO LoadStandardIcon overflow. ASAN aborts on the sample so a file is added.
    //  [PF]  4. CVE-2020-24293 PSD psdThumbnail overflow. Reachable through a TIFF that embeds a Photoshop
    //           thumbnail. Patched and the SNC-2462 TIFF above is the sample that guards it.
    //  [PF]  5. CVE-2020-24295 PSD ReadImageLine overflow. The header depth was never checked. A depth of 64
    //           gets an 8-bit dib, but each row is still copied with 8 bytes per sample, so the copy writes past
    //           the dib. Patched to accept only depth 1, 8, 16 and 32. FreeImage picks the loader from the
    //           content, so the sample is a PSD named .jpg. The sample must fail to load. The old loader crashes
    //           on it, which also fails the load, so the test passes without the patch too.
    //  [PF]  6. CVE-2021-40263 tiled TIFF memcpy overflow. ASAN aborts on the sample so a file is added.
    //  [  ]  7. CVE-2021-40265 JPEG SOF overflow. Skipped, libjpeg-turbo never turns it into a failing decode.
    //  [  ]  8. CVE-2023-47992 MemoryReadProc overflow. Skipped, IsolatedGfx loads from files and never from memory.
    //  [  ]  9. CVE-2023-47994 RLE4 BMP malloc overflow. Skipped, it needs a huge bitmap that cannot stay thumbnailable.
    //  [P ] 10. CVE-2024-28566 AssignPixel overflow. Patched only. The bad write goes through AssignPixel and not memcpy,
    //           so uninstrumented FreeImage leaves ASAN quiet.
    //
    // Top EPSS CVEs:
    //  [P ]  1. CVE-2019-12211 tiled TIFF memcpy. Patched only. The CVE-2021-40263 patch already clamps the same copy,
    //           so IsolatedGfx passes without this one.
    //  [PF]  2. CVE-2019-12213 TIFF SubIFD stack exhaustion. ASAN aborts on the sample so a file is added.
    //  [  ]  3. CVE-2019-12212 JXR StreamCalcIFDSize recursion. Skipped, JXR is not a gfxworker format and the bug lives in jxrlib.
    //  [  ]  4. CVE-2015-0852 PCX window underflow. Skipped, FreeImage 3.18.0 already fixes it.
    //  [  ]  5. CVE-2016-5684 XPM chars per pixel overflow. Skipped, FreeImage 3.18.0 already fixes it.
    //  [  ]  6. CVE-2019-12214 OpenJPEG j2k_read_ppm_v3 overflow. Skipped, the bug is in OpenJPEG 2.0 to 2.1.0 and
    //           this tree uses external OpenJPEG 2.5.
    //  [PF]  7. CVE-2020-24293 PSD psdThumbnail overflow. Same bug as Top CVSS 4.
    //  [PF]  8. CVE-2020-24292 ICO LoadStandardIcon overflow. Same bug as Top CVSS 3.
    //  [PF]  9. CVE-2020-24295 PSD ReadImageLine overflow. Same bug as Top CVSS 5.
    //  [PF] 10. CVE-2021-40263 tiled TIFF memcpy overflow. Same bug as Top CVSS 6.
    //  [PF] 11. CVE-2020-22524 PFM GetScanLine overflow. Patched to reject a non-positive size as a parse error. The sample
    //           must fail to load so a file is added.
    //  [PF] 12. CVE-2021-40266 TIFF ReadPalette null dereference. ASAN aborts on the sample so a file is added.
    //  [  ] 13. CVE-2023-47997 TIFF separate-planar Bpc zero infinite loop. Skipped, the CVE-2024-28566 patch already returns
    //           when Bpc is 0 so it cannot loop.
    //  [  ] 14. CVE-2021-40265 JPEG SOF overflow. Same bug as Top CVSS 7.
    //  [PF] 15. CVE-2020-24294 PSD UnpackRLE overflow. Same bug as Non-CVE overlay 12, which patches UnpackRLE()
    //           and has the samples. FreeImage picks the loader from the content, so gfxworker opens a PSD
    //           named .jpg.
    //  [  ] 16. CVE-2021-40264 FreeImage_CloneTag null dereference. Skipped, IsolatedGfx cannot reach the null path.
    //  [  ] 17. CVE-2021-40262 PluginRAW Validate stack exhaustion. Skipped, the bug is in LibRawLite and this tree
    //           uses external LibRaw.
    //  [  ] 18. CVE-2023-47995 AllocateBitmap excessive size. Skipped, it needs a huge bitmap that cannot stay thumbnailable.
    //  [  ] 19. CVE-2023-47994 RLE4 BMP malloc overflow. Same bug as Top CVSS 9.
    //  [  ] 20. CVE-2023-47992 MemoryReadProc overflow. Same bug as Top CVSS 8.
    //  [PF] 21. CVE-2024-31570 XPM sprintf overflow. Same bug as Top CVSS 1.
    //  [PF] 22. CVE-2023-47996 jpeg_read_exif_dir thumbnail offset overflow. ASAN aborts on the sample so a file is added.
    //  [PF] 23. CVE-2023-47993 jpeg_read_exif_dir IFD0 next-offset out of bounds read. ASAN aborts on the sample.
    //  [PF] 24. CVE-2020-21427 BMP LoadPixelDataRLE8 overflow. Patched to reject RLE8 unless the DIB is 8-bit.
    //           The sample must fail to load.
    //  [PF] 25. CVE-2024-9029 IPTC read_iptc_profile over-read. ASAN aborts on the sample so a file is added.
    //  [PF] 26. CVE-2020-21428 DDS LoadRGB heap overflow. Patched to reject invalid bit counts and clamp reads.
    //           The sample must fail to load.
    //
    // Non-CVE overlay:
    //  [PF]  1. MNG pHYs/bKGD unguarded memcpy. ASAN aborts on the sample so a file is added.
    //  [P ]  2. MNG tEXt unterminated value. Patched only. The strlen stays inside the chunk-length malloc, so uninstrumented
    //           FreeImage leaves ASAN quiet.
    //  [PF]  3. PluginIFF infinite loop on a truncated chunk list. Patched to bound the chunk walk.
    //           The sample uses an ANNO chunk with size 0, not BMHD, so Load does not bail out early.
    //           The sample must fail to load.
    //  [PF]  4. PluginXBM infinite loop because readChar cannot return EOF. Patched to propagate EOF.
    //           readLine() in the same file also ignored a short read and wrote the NUL one byte
    //           past line[MAX_LINE]. That store is not a memcpy, so this test cannot see it.
    //           The sample must fail to load.
    //  [P ]  5. PluginXBM raster_length int overflow. Patched only. A wrapped size gives Load() a small buffer
    //           to read width x height bits from, but it needs a DIB of about 4GB, so no sample is added.
    //  [PF]  6. Exif reader NULL dereference. An empty WebP EXIF chunk reaches jpeg_read_exif_profile_raw() and
    //           jpeg_read_exif_profile() as a NULL buffer. ASAN aborts on the sample so a file is added.
    //  [P ]  7. jpeg_read_exif_dir() IFD entry count past the Exif buffer. Patched only. ReadUint16() reads the
    //           bytes directly and not through memcpy, so uninstrumented FreeImage leaves ASAN quiet.
    //  [PF]  8. psd_read_exif_profile() TIFF header past a short PSD Exif resource. FreeImage picks the loader
    //           from the content, so the sample is a PSD named .jpg. Its 2-byte resource makes the byte order
    //           memcmp() read past the buffer. ASAN aborts on the sample so a file is added.
    //  [PF]  9. PluginRAS 24bpp row loop with a 16-bit pixel counter. A width above 65535 never ends the loop,
    //           which keeps writing past the dib. The line length is made 32-bit too. ASAN aborts on the sample
    //           so a file is added.
    //  [P ] 10. PluginIFF PBM ByteRun1 run that runs past the row. The row size was checked only between
    //           packets, not inside a literal or repeat run. Patched only. The bad write is a plain store and
    //           not memcpy, so uninstrumented FreeImage leaves ASAN quiet.
    //  [PF] 11. PluginPSD channel count read as a signed short. A 0x8000 field becomes a huge unsigned value.
    //           FreeImage picks the loader from the content, so the sample is a PSD named .jpg. Patched to
    //           reject a channel count outside 1 to 56. The sample must fail to load.
    //  [PF] 12. PluginPSD UnpackRLE() packet past the compressed row or past the decoded row. The remaining length
    //           is unsigned and wrapped below zero when a literal run was too long or a repeat packet had no data
    //           byte. The row pointer also moved by the full run and passed the row end, so the next copy got a
    //           negative size. The samples are PSDs named .jpg, one for each case. ASAN aborts on the samples so
    //           files are added.
    //  [PF] 13. PluginPICT row decoders write past the row. In UnpackBits() one flag byte of 0x81 asks for a
    //           128-unit run on an 8-byte row. UnpackPictRow(), used by Unpack8Bits() and Unpack32Bits(), had no
    //           bound at all, and Unpack32Bits() read 4 planes from a buffer of only rowBytes. expandBuf8() also
    //           read and wrote extra pixels after an odd run, and a row with rowBytes below 8 was expanded by
    //           its width and not by rowBytes. Those two are plain stores that ASAN cannot see, but they also hit
    //           valid 1-bit and 4-bit files. FreeImage picks the loader from the content, so the samples are
    //           PICTs named .jpg. ASAN aborts on the samples so files are added. A run that passes the row end
    //           is cut there and keeps the pixels that fit, because the last byte of a valid 1-bit or 4-bit
    //           row is padded. PictRunPastRowEndKeepsPixels below checks the pixels of such a file.
    //  [PF] 14. PluginRAS width above INT_MAX. FreeImage_AllocateHeader() takes the absolute value of the width as
    //           an int, so 0xFFFFFFFF gives a 1-pixel dib, but the row is read with the header width. Patched to
    //           reject a zero size, a width above INT_MAX / 4 and a height above INT_MAX. The sample must fail
    //           to load.
    //  [PF] 15. PluginRAS RMT_EQUAL_RGB colormap on a 24-bit or 32-bit dib. That dib has no palette, so the
    //           colormap was written through NULL. Patched to skip the colormap. RMT_RAW also read a colormap of
    //           up to 4GB into memory only to drop it, and now it is skipped too. ASAN aborts on the sample so a
    //           file is added.
    //  [PF] 16. PluginIFF PBM ByteRun1 BODY that ends after a 0x80 no-op packet. The failed read left the count
    //           at 0x80, so the row loop never ended. Patched to end the row when the count cannot be read.
    //           The sample used to hang and must now load.
    //  [PF] 17. PluginPSD width and height stored as int. 0xFFFFFFFF becomes -1 and passed the 30000 limit, and
    //           PSB had no limit, so 56 channels times a huge height wrapped the size of the RLE row table.
    //           Patched to reject a size outside 1 to 30000 for PSD and 1 to 300000 for PSB. The samples are
    //           PSDs named .jpg. They must fail to load.
    //  [PF] 18. PluginPICT ReadColorTable() writes up to 65535 colors into a 256-entry table on the stack.
    //           Patched to read the extra colors but not store them. The sample is a PICT named .jpg. ASAN
    //           aborts on the sample so a file is added.
    //  [P ] 19. PluginRAS and PluginIFF ILBM row offset. It was a 32-bit unsigned product of the pitch and the
    //           row number. That wraps when the dib is larger than 4GB, so the rows were written outside the dib.
    //           Patched to use FreeImage_GetScanLine(), which computes the offset in size_t. Patched only. A
    //           sample needs a DIB of more than 4GB, so no sample is added.
    //  [P ] 20. Buffers that a short file leaves partly unwritten, so old heap or stack memory ended up in the
    //           image: the PluginRAS colormap and row buffers, the PluginIFF ILBM row buffer, the PluginPSD line
    //           cache and RLE row, and the PluginPICT color table. Patched to zero them and to unpack only the
    //           RLE bytes that were read. The RAS row buffers and the IFF ILBM row buffer are also checked for
    //           NULL. Patched only. ASAN cannot see a read of uninitialised memory.
    //  [PF] 21. PluginRAS RMT_EQUAL_RGB colormap with 1 << depth entries per color. The size check was inverted,
    //           so a full colormap, which every 8-bit netpbm file has, was rejected as "Invalid palette".
    //           Patched to read up to 1 << depth entries per color and skip the rest of the colormap. The
    //           sample used to fail to load and must now load.
    //  [P ] 22. PluginRAS ReadData() kept the RLE state in static variables. A run left over from one image
    //           went into the next image, and the gfx worker threads raced on the state. Patched to keep the
    //           state in Load() for each image. Patched only. The test checks only that the load succeeds, and
    //           TSAN cannot see the race because FreeImage is not instrumented.
    //  [PF] 23. PluginPICT reserved opcode in 0xD0 to 0xFE or from 0x8100 with a negative 32-bit length. The
    //           seek moved back, so two such opcodes jumped between each other forever. Patched to reject a
    //           negative length. The bound was also written as decimal 8100 and not 0x8100, so opcodes from
    //           0x1FA4 to 0x7FFF read a 32-bit length that they do not have. That is fixed too. The sample is
    //           a PICT named .jpg. It used to hang and must now fail to load.
    //  [PF] 24. PluginPICT 0x8200 QuickTime opcode near the end of the file. The search for the JPEG header
    //           counted only the bytes that it could read, so at the end of the file it never ended. Patched
    //           to stop when a read fails. The sample is a PICT named .jpg. It used to hang and must now fail
    //           to load.
    //  [PF] 25. PluginRAS 32-bit row with an odd width. The pad byte came from the width in pixels and not
    //           from the row size in bytes. A 32-bit row is always an even number of bytes and has no pad
    //           byte, so one extra byte was read and every row after the first was shifted. Patched to use the
    //           row size in bytes. RasOddWidth32BitRowsStayAligned below checks the pixels of such a file.

    const std::vector<Image> images{
        {GOOD_IMAGE,                                                    true},
        {SNC_2462_TIFF,                                                 true},
        {"gfx-processing-crash/FreeImage-CVE-2024-31570.xpm",           true},
        {"gfx-processing-crash/FreeImage-CVE-2025-70968.tga",           true},
        {"gfx-processing-crash/FreeImage-CVE-2020-24292.ico",           true},
        {"gfx-processing-crash/FreeImage-CVE-2021-40263.tif",           true},
        {"gfx-processing-crash/FreeImage-CVE-2019-12213.tif",           true},
        {"gfx-processing-crash/FreeImage-CVE-2020-22524.pfm",           false},
        {"gfx-processing-crash/FreeImage-CVE-2021-40266.tif",           true},
        {"gfx-processing-crash/FreeImage-CVE-2023-47996.jpg",           true},
        {"gfx-processing-crash/FreeImage-CVE-2023-47993.jpg",           true},
        {"gfx-processing-crash/FreeImage-CVE-2020-21427.bmp",           false},
        {"gfx-processing-crash/FreeImage-CVE-2024-9029.tif",            true},
        {"gfx-processing-crash/FreeImage-mng-phys-bkgd.mng",            true},
        {"gfx-processing-crash/FreeImage-CVE-2020-21428.dds",           false},
        {"gfx-processing-crash/FreeImage-iff-infinite-loop.iff",        false},
        {"gfx-processing-crash/FreeImage-xbm-infinite-loop.xbm",        false},
        {"gfx-processing-crash/FreeImage-webp-empty-exif.webp",         true},
        {"gfx-processing-crash/FreeImage-psd-short-exif.jpg",           true},
        {"gfx-processing-crash/FreeImage-ras-16bit-counter.ras",        true},
        {"gfx-processing-crash/FreeImage-psd-channel-count.jpg",        false},
        {"gfx-processing-crash/FreeImage-psd-rle-literal-overread.jpg", true},
        {"gfx-processing-crash/FreeImage-psd-rle-repeat-overread.jpg",  true},
        {"gfx-processing-crash/FreeImage-psd-rle-row-overrun.jpg",      true},
        {"gfx-processing-crash/FreeImage-pict-unpackbits-overflow.jpg", true},
        {"gfx-processing-crash/FreeImage-pict-8bit-row-overflow.jpg",   true},
        {"gfx-processing-crash/FreeImage-pict-8bit-short-row.jpg",      true},
        {"gfx-processing-crash/FreeImage-pict-32bit-row-overflow.jpg",  true},
        {"gfx-processing-crash/FreeImage-ras-negative-width.ras",       false},
        {"gfx-processing-crash/FreeImage-ras-rgb-colormap.ras",         true},
        {"gfx-processing-crash/FreeImage-iff-pbm-rle-eof-loop.iff",     true},
        {"gfx-processing-crash/FreeImage-psd-negative-width.jpg",       false},
        {"gfx-processing-crash/FreeImage-psb-rle-table-wrap.jpg",       false},
        {"gfx-processing-crash/FreeImage-pict-color-table.jpg",         true},
        {"gfx-processing-crash/FreeImage-ras-full-colormap.ras",        true},
        {"gfx-processing-crash/FreeImage-psd-depth-64.jpg",             false},
        {"gfx-processing-crash/FreeImage-pict-reserved-op-loop.jpg",    false},
        {"gfx-processing-crash/FreeImage-pict-jpeg-eof-loop.jpg",       false},
        {"gfx-processing-crash/FreeImage-pict-bitmap-runs.jpg",         true},
        {"gfx-processing-crash/FreeImage-ras-32bit-odd-width.ras",      true},
    };
    // clang-format on

    MegaApi* api = megaApi[0].get();

    for (const auto& image: images)
    {
        SCOPED_TRACE("Processing " + image.remotePath);

        const auto filename = fs::path(image.remotePath).filename().string();
        if (!getFileFromArtifactory("test-data/" + image.remotePath, fs::path{filename}))
        {
            ADD_FAILURE() << "failed to download " << image.remotePath;
            continue;
        }

        EXPECT_EQ(
            api->createThumbnail(filename.c_str(), thumbnailNameFor(image.remotePath).c_str()),
            image.expectSuccess);
        EXPECT_EQ(api->createPreview(filename.c_str(), previewNameFor(image.remotePath).c_str()),
                  image.expectSuccess);
    }

    LOG_info << "___TEST GfxProcessesImagesSuccessfully end___";
}

/*
 * A genuinely undecodable image must fail cleanly. Processing must return false
 * and the process must keep serving following calls instead of crashing.
 */
TEST_F(SdkTestIsolatedGfx, GfxFailsToProcessInvalidImageWithoutCrashing)
{
    LOG_info << "___TEST GfxFailsToProcessInvalidImageWithoutCrashing";

    MegaApi* api = megaApi[0].get();

    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + INVALID_IMAGE, INVALID_IMAGE));
    ASSERT_FALSE(api->createThumbnail(INVALID_IMAGE, thumbnailNameFor(INVALID_IMAGE).c_str()))
        << "create invalid image's thumbnail should fail";

    // The process stayed healthy, a valid image is still processed successfully
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + GOOD_IMAGE, GOOD_IMAGE));
    ASSERT_TRUE(api->createThumbnail(GOOD_IMAGE, thumbnailNameFor(GOOD_IMAGE).c_str()))
        << "create thumbnail should succeed";

    LOG_info << "___TEST GfxFailsToProcessInvalidImageWithoutCrashing end___";
}

/**
 * @brief MediaInfoUnidentifiableFileIsMarkedNotIdentified
 *          Upload a file with a media extension that mediainfo cannot identify, and check the
 *          upload completes carrying the "not identified" marker rather than no attribute.
 *
 * Extraction gives up once it has read past its byte limit without having identified both a
 * video stream and its duration (mediaInfoOpenFileWithLimits, "could not extract mediainfo data
 * within reasonable limits"), so a file of that size holding no media satisfies it without
 * needing a checked-in reproducer. The file is generated here rather than downloaded.
 *
 * The marker is the point: it records the build and library version that could not read the
 * file, so timeToRetryMediaPropertyExtraction stops every later download from extracting again.
 * A file uploaded with no fa_media at all never reaches that check.
 *
 * Unlike MediaInfoContinueSuccessfullyAfterCrash below, this covers a file the parser gives up
 * on, not the worker crashing, so it needs no crash reproducer and can run.
 */
TEST_F(SdkTestIsolatedGfx, MediaInfoUnidentifiableFileIsMarkedNotIdentified)
{
    LOG_info << "___TEST MediaInfoUnidentifiableFileIsMarkedNotIdentified";

    MegaApi* api = megaApi[0].get();

    // Must exceed the 10 MB read limit that extractMediaPropertyFileAttributes passes to
    // mediaInfoOpenFileWithLimits; the content is random so nothing is identified before then.
    static constexpr size_t SIZE_BEYOND_EXTRACTION_LIMIT = 11 * 1024 * 1024;
    const sdk_test::LocalTempFile mediaFile{fs::path{"extraction_failure.mp4"},
                                            SIZE_BEYOND_EXTRACTION_LIMIT};

    auto node = sdk_test::uploadFile(api, mediaFile.getPath());
    ASSERT_TRUE(node) << "the upload must complete even though the file could not be identified";

    // The marker cannot be seen through the media getters: MediaProperties::getMediaProperty
    // discards any shortformat >= 254, and the marker is 255, so getShortformat() and friends
    // report -1 for it exactly as they would for a file with no attribute at all. Assert on the
    // raw attribute string instead - that a type 8 attribute exists is the whole point, and
    // without it every later download of this file extracts again.
    //
    // It also arrives with the action packet that creates the node, which can still be in flight
    // when onTransferFinish releases the upload, so re-read rather than trusting the first copy.
    const MegaHandle nodeHandle = node->getHandle();
    const std::string mediaAttribute = ":" + std::to_string(::mega::fa_media) + "*";
    std::unique_ptr<char[]> attributes;
    ASSERT_TRUE(WaitFor(
        [&api, &node, &attributes, nodeHandle, &mediaAttribute]()
        {
            node.reset(api->getNodeByHandle(nodeHandle));
            if (!node)
                return false;
            attributes.reset(node->getFileAttrString());
            return attributes &&
                   std::string{attributes.get()}.find(mediaAttribute) != std::string::npos;
        },
        60000))
        << "an unidentifiable file must still carry a media attribute, but none arrived";

    // And nothing bogus must surface from it. These alone are what the test used to assert, and
    // they pass just as happily when no attribute was attached at all.
    EXPECT_EQ(node->getShortformat(), -1) << "the marker must not be reported as a real format";
    EXPECT_EQ(node->getHeight(), -1) << "no real media properties should be reported";
    EXPECT_EQ(node->getWidth(), -1) << "no real media properties should be reported";
}

/**
 * @brief MediaInfoContinueSuccessfullyAfterCrash
 *          1. upload a media file and check its media properties are correctly extracted
 *          2. upload a media file which causes a gfx process crash during extraction
 *             (the upload itself must still complete - see GfxMediaJob::complete,
 *             which drops the pending fa_media requirement rather than leaving the transfer
 *             waiting on an attribute that will never arrive)
 *          3. upload a media file and check its properties are still correctly extracted,
 *             proving the worker recovered
 *
 * @note A crash can also drop a second, unrelated call that is in flight. The dying worker
 * still accepts connections for a short time, so that call is lost as well.
 *
 * @note Unlike thumbnails, there is no createThumbnail-equivalent direct entry point for media
 * info - extraction is only reachable through Transfer::addAnyMissingMediaFileAttributes, so
 * this test drives it through a real upload rather than calling the gfx pipeline directly.
 *
 * @todo DISABLED because CRASH_VIDEO does not exist in artifactory yet. No MediaInfoLib crash
 * reproducer is currently checked in.
 * Racing the image-crash path against a real upload was tried as a workaround and rejected: gfx
 * jobs run one at a time off a single client-side queue (GfxProc::loop), so a crash loop on
 * another thread does not keep the worker down for the media job's turn - it just adds more
 * turns to the same queue, and the media job can land in a healthy gap between them. Source a
 * real reproducer - e.g. from whoever debugged the media info crashes - and upload it to
 * test-data/gfx-processing-crash/, then point CRASH_VIDEO at it and remove DISABLED_.
 */
TEST_F(SdkTestIsolatedGfx, DISABLED_MediaInfoContinueSuccessfullyAfterCrash)
{
    LOG_info << "___TEST MediaInfoContinueSuccessfullyAfterCrash";

    MegaApi* api = megaApi[0].get();

    const auto checkVideoProperties = [](MegaNode* node)
    {
        ASSERT_TRUE(node);
        EXPECT_EQ(node->getDuration(), GOOD_VIDEO_DURATION_SECS)
            << "Duration is not correct or unavailable.";
        EXPECT_EQ(node->getHeight(), GOOD_VIDEO_HEIGHT_PX)
            << "Height is not correct or unavailable.";
        EXPECT_EQ(node->getWidth(), GOOD_VIDEO_WIDTH_PX) << "Width is not correct or unavailable.";
    };

    // 1. Upload a media file and check its properties are correctly extracted
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/"} + GOOD_VIDEO, GOOD_VIDEO));
    auto goodNode = sdk_test::uploadFile(api, fs::path{GOOD_VIDEO});
    ASSERT_NO_FATAL_FAILURE(checkVideoProperties(goodNode.get()));

    // 2. Upload a media file which crashes the gfx process during extraction. The upload must
    // still complete - only the media properties are missing - because GfxMediaJob::complete
    // drops the pending fa_media requirement on failure instead of leaving putnodes waiting.
    fs::path crashDestination{"crash.mp4"};
    ASSERT_TRUE(getFileFromArtifactory(CRASH_VIDEO, crashDestination));
    auto crashNode = sdk_test::uploadFile(api, crashDestination);
    ASSERT_TRUE(crashNode) << "upload should still complete after a media info crash";
    EXPECT_EQ(crashNode->getDuration(), -1) << "media properties should not be set after a crash";
    EXPECT_EQ(crashNode->getWidth(), -1) << "media properties should not be set after a crash";
    EXPECT_EQ(crashNode->getHeight(), -1) << "media properties should not be set after a crash";

    // Don't make a call too quickly. The dying worker can still accept it and drop it.
    std::this_thread::sleep_for(std::chrono::milliseconds{200});

    // 3. Upload a media file and check its properties are still correctly extracted, i.e. the
    // worker recovered from the crash above.
    auto recoveredNode = sdk_test::uploadFile(api, fs::path{GOOD_VIDEO}, nullptr, "recovered.mp4");
    ASSERT_NO_FATAL_FAILURE(checkVideoProperties(recoveredNode.get()));

    LOG_info << "___TEST MediaInfoContinueSuccessfullyAfterCrash end___";
}

TEST_F(SdkTestIsolatedGfx, ThumbnailSupportTransparency)
{
    LOG_info << "___TEST ThumbnailSupportTransparency";

    // Download test data
    ASSERT_TRUE(
        getFileFromArtifactory(std::string{"test-data/"} + TRANSPARENCY_IMAGE, TRANSPARENCY_IMAGE));

    // Thumbnail and preview
    MegaApi* api = megaApi[0].get();
    const auto thumbnail = thumbnailNameFor(TRANSPARENCY_IMAGE);
    const auto preview = previewNameFor(TRANSPARENCY_IMAGE);
    ASSERT_TRUE(api->createThumbnail(TRANSPARENCY_IMAGE, thumbnail.c_str()))
        << "create thumbnail should succeed";
    ASSERT_TRUE(api->createPreview(TRANSPARENCY_IMAGE, preview.c_str()))
        << "create preview should succeed";

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    // Check all are transparency images
    ASSERT_TRUE(isTransparency(fs::path{TRANSPARENCY_IMAGE}, FIF_PNG));
    ASSERT_EQ(FreeImage_GetFileType(thumbnail.c_str(), 0), FIF_PNG);
    ASSERT_TRUE(isTransparency(fs::path{thumbnail}, FIF_PNG));
    ASSERT_EQ(FreeImage_GetFileType(preview.c_str(), 0), FIF_JPEG);
    ASSERT_FALSE(isTransparency(fs::path{preview}, FIF_JPEG));

    LOG_info << "___TEST ThumbnailSupportTransparency end___";
}

TEST_F(SdkTestIsolatedGfx, MetaDataIsRemoved)
{
    LOG_info << "___TEST MetaDataIsRemoved";

    // Download test data
    ASSERT_TRUE(
        getFileFromArtifactory(std::string{"test-data/"} + ORIENTATION_IMAGE, ORIENTATION_IMAGE));

    // Thumbnail and preview
    MegaApi* api = megaApi[0].get();
    const auto thumbnail = thumbnailNameFor(ORIENTATION_IMAGE);
    const auto preview = previewNameFor(ORIENTATION_IMAGE);
    ASSERT_TRUE(api->createThumbnail(ORIENTATION_IMAGE, thumbnail.c_str()))
        << "create thumbnail should succeed";
    ASSERT_TRUE(api->createPreview(ORIENTATION_IMAGE, preview.c_str()))
        << "create preview should succeed";

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    // The original image has more than one EXIF data
    ASSERT_GT(getMetadataCount(fs::path{ORIENTATION_IMAGE}, FIF_JPEG), 1);

    // The thumbnail and preview has none EXIF data
    ASSERT_EQ(getMetadataCount(fs::path{preview}, FIF_JPEG), 0);
    ASSERT_EQ(getMetadataCount(fs::path{thumbnail}, FIF_JPEG), 0);

    LOG_info << "___TEST MetaDataIsRemoved end___";
}

/*
 * A PICT RLE run that goes past the end of the row must keep the pixels that fit.
 * A 1-bit row of width 100 is stored in 14 bytes, which unpack to 112 pixels, so the
 * last run of every row passes the row end even in a valid file. All pixels of the
 * sample are 1. Row 0 is one packed run, row 1 is one literal run, and row 2 ends with
 * a packed run that only partly fits. A decoder that drops a whole run leaves rows 0
 * and 1 empty.
 */
TEST(SdkTestIsolatedGfxDecode, PictRunPastRowEndKeepsPixels)
{
    LOG_info << "___TEST PictRunPastRowEndKeepsPixels";

    static constexpr const char* PICT_RUNS_IMAGE = "FreeImage-pict-bitmap-runs.jpg";
    ASSERT_TRUE(
        getFileFromArtifactory(std::string{"test-data/gfx-processing-crash/"} + PICT_RUNS_IMAGE,
                               PICT_RUNS_IMAGE));

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    const auto dib = load(fs::path{PICT_RUNS_IMAGE}, FIF_PICT);
    ASSERT_TRUE(dib) << "Failed to load " << PICT_RUNS_IMAGE;

    const unsigned width = FreeImage_GetWidth(dib.get());
    const unsigned height = FreeImage_GetHeight(dib.get());
    ASSERT_EQ(width, 100u);
    ASSERT_EQ(height, 3u);

    for (unsigned y = 0; y < height; y++)
    {
        // FreeImage stores the bottom row first
        const BYTE* const line = FreeImage_GetScanLine(dib.get(), static_cast<int>(height - 1 - y));
        const auto setPixels = static_cast<unsigned>(std::count(line, line + width, BYTE{1}));
        EXPECT_EQ(setPixels, width) << "row " << y;
    }

    LOG_info << "___TEST PictRunPastRowEndKeepsPixels end___";
}

/*
 * The rows of a 32-bit RAS with an odd width must stay aligned. Sun raster pads each row
 * to an even number of bytes, and a 32-bit row never needs a pad byte. The sample is
 * 3x2 with known colors. A decoder that reads a pad byte shifts the second row by one byte.
 */
TEST(SdkTestIsolatedGfxDecode, RasOddWidth32BitRowsStayAligned)
{
    LOG_info << "___TEST RasOddWidth32BitRowsStayAligned";

    static constexpr const char* RAS_IMAGE = "FreeImage-ras-32bit-odd-width.ras";
    ASSERT_TRUE(getFileFromArtifactory(std::string{"test-data/gfx-processing-crash/"} + RAS_IMAGE,
                                       RAS_IMAGE));

    // Use this to ensure FreeImage library is initialized for once
    [[maybe_unused]] const auto a =
        ::mega::makeUniqueFrom(MegaGfxProvider::createInternalInstance());

    const auto dib = load(fs::path{RAS_IMAGE}, FIF_RAS);
    ASSERT_TRUE(dib) << "Failed to load " << RAS_IMAGE;
    ASSERT_EQ(FreeImage_GetWidth(dib.get()), 3u);
    ASSERT_EQ(FreeImage_GetHeight(dib.get()), 2u);
    ASSERT_EQ(FreeImage_GetBPP(dib.get()), 32u);

    struct Rgb
    {
        BYTE red;
        BYTE green;
        BYTE blue;
    };

    // Top row first
    const Rgb expected[2][3]{
        {{0xFF, 0x00, 0x00}, {0x00, 0xFF, 0x00}, {0x00, 0x00, 0xFF}},
        {{0xFF, 0xFF, 0xFF}, {0x10, 0x20, 0x30}, {0x80, 0x80, 0x80}},
    };

    for (unsigned y = 0; y < 2; y++)
    {
        for (unsigned x = 0; x < 3; x++)
        {
            RGBQUAD color{};
            // FreeImage stores the bottom row first
            ASSERT_TRUE(FreeImage_GetPixelColor(dib.get(), x, 1 - y, &color));
            EXPECT_EQ(color.rgbRed, expected[y][x].red) << "x " << x << " y " << y;
            EXPECT_EQ(color.rgbGreen, expected[y][x].green) << "x " << x << " y " << y;
            EXPECT_EQ(color.rgbBlue, expected[y][x].blue) << "x " << x << " y " << y;
        }
    }

    LOG_info << "___TEST RasOddWidth32BitRowsStayAligned end___";
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
/*
 * The worker is asked to crash on purpose with a test-only command. A crash used
 * to be produced only by feeding a malformed image that hit a bug, which is a
 * fragile approach because fixing the bug removes the crash. The explicit command
 * is deterministic and does not rely on any bug.
 *
 * Genuineness of the test relies on the automatic restart. Without it the second
 * processing never succeeds because the worker stays dead.
 */
TEST(SdkTestIsolatedGfxRestart, WorkerIsRespawnedAfterCrash)
{
    using ::mega::GfxDimension;
    using ::mega::GfxIsolatedProcess;
    using ::mega::gfx::GfxClient;

#ifdef _WIN32
    const std::string workerName{"gfxworker.exe"};
#else
    const std::string workerName{"gfxworker"};
#endif

    const std::string endpointName{"gfx_restart_test_" + std::to_string(::mega::getCurrentPid())};
    const auto executable = (sdk_test::getTestDataDir() / workerName).string();
    ASSERT_TRUE(fs::exists(executable)) << "gfxworker executable not found: " << executable;

    // A valid image whose successful processing is used as the liveness probe
    const fs::path image = fs::absolute(fs::path{"gfx_restart_logo.png"});
    ASSERT_TRUE(getFileFromArtifactory("test-data/logo.png", image));

    const std::vector<GfxDimension> dimensions{
        {200, 0}, // thumbnail
        {1000, 1000} // preview
    };

    // The worker must eventually process the image. It is retried a bounded number of
    // times to bridge the gap while the worker is starting up or restarting after a crash.
    // A healthy worker succeeds within the first attempts, a worker that is never restarted
    // exhausts the attempts and makes the caller fail
    const auto processesEventually = [&]() -> bool
    {
        for (int attempt = 0; attempt < 10; attempt++)
        {
            std::vector<std::string> images;
            if (GfxClient::create(endpointName)
                    .runGfxTask(image.filename().string(), image.string(), dimensions, images) &&
                images.size() == dimensions.size() && !images[0].empty() && !images[1].empty())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
        }
        return false;
    };

    // Starting the isolated process spawns the worker, keeps it alive and restarts it
    // automatically whenever it exits or crashes
    GfxIsolatedProcess process{
        GfxIsolatedProcess::Params{endpointName, executable, std::chrono::seconds{9}}};

    // The worker is up and serving
    ASSERT_TRUE(processesEventually()) << "worker did not come up";

    // Crash the worker on purpose. runAbort() returns only after the old worker has exited,
    // so the next probe can't be answered by it while it is still finishing.
    ASSERT_TRUE(GfxClient::create(endpointName).runAbort()) << "worker did not exit after abort";

    // It must be respawned and serve again
    ASSERT_TRUE(processesEventually()) << "worker was not respawned after the crash";
}
#endif
