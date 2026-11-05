vcpkg_from_sourceforge(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO freeimage/Source%20Distribution
    REF 3.18.0
    FILENAME "FreeImage3180.zip"
    SHA512 9d9cc7e2d57552c3115e277aeb036e0455204d389026b17a3f513da5be1fd595421655488bb1ec2f76faebed66049119ca55e26e2a6d37024b3fb7ef36ad4818
    PATCHES
        disable-plugins-depending-on-internal-third-party-libraries.patch
        use-external-jpeg.patch
        use-external-jxrlib.patch
        use-external-libtiff.patch
        use-external-openjpeg.patch
        use-external-png-zlib.patch
        use-external-rawlib.patch
        use-external-webp.patch
        use-external-openexr.patch
        use-freeimage-config-include.patch
        fix-function-overload.patch
        use-typedef-as-already-declared.patch
        use-functions-to-override-libtiff-warning-error-handlers.patch
        remove_auto_ptr.patch
        rawlib-build-fix.patch
        typedef-xcode.patch
        # Our non-CVE patches (crashes etc.)
        mega-fix-tiff-icc-use-after-free.patch
        mega-fix-psd-thumbnail-allocation.patch
        mega-fix-mng-phys-bkgd-length.patch
        mega-fix-mng-text-unterminated.patch
        mega-fix-iff-infinite-loop.patch
        mega-fix-xbm-infinite-loop.patch
        mega-fix-xbm-size-overflow.patch
        mega-fix-exif-short-buffer.patch
        mega-fix-ras-16bit-pixel-counter.patch
        mega-fix-ras-signed-dimensions.patch
        mega-fix-ras-colormap.patch
        mega-fix-ras-row-buffer.patch
        mega-fix-ras-full-colormap.patch
        mega-fix-ras-scanline-offset.patch
        mega-fix-ras-rle-state.patch
        mega-fix-ras-32bit-row-padding.patch
        mega-fix-iff-pbm-rle-row-overflow.patch
        mega-fix-iff-pbm-rle-eof-loop.patch
        mega-fix-iff-ilbm-uninitialized-row.patch
        mega-fix-iff-ilbm-scanline-offset.patch
        mega-fix-psd-channel-count-range.patch
        mega-fix-psd-rle-row-bounds.patch
        mega-fix-psd-header-size-range.patch
        mega-fix-psd-uninitialized-line.patch
        mega-fix-psd-depth-range.patch
        mega-fix-pict-row-overflow.patch
        mega-fix-pict-color-table-overflow.patch
        mega-fix-pict-uninitialized-palette.patch
        mega-fix-pict-opcode-loop.patch
        # Top CVSS CVEs
        mega-CVE-2024-31570.patch
        mega-CVE-2025-70968.patch
        mega-CVE-2020-24292.patch
        mega-CVE-2021-40263.patch
        mega-CVE-2024-28566.patch
        # Top EPSS CVEs
        mega-CVE-2019-12211.patch
        mega-CVE-2019-12213.patch
        mega-CVE-2020-22524.patch
        mega-CVE-2021-40266.patch
        mega-CVE-2023-47996.patch
        mega-CVE-2023-47993.patch
        mega-CVE-2020-21427.patch
        mega-CVE-2020-21428.patch
        mega-CVE-2024-9029.patch
)

file(COPY "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt"
          "${CMAKE_CURRENT_LIST_DIR}/FreeImageConfig-static.h"
          "${CMAKE_CURRENT_LIST_DIR}/FreeImageConfig-dynamic.h" 
    DESTINATION "${SOURCE_PATH}"
)

# This is not strictly necessary, but to make sure
# that no "internal" libraries are used we remove them
file(REMOVE_RECURSE
    "${SOURCE_PATH}/Source/LibJPEG"
    "${SOURCE_PATH}/Source/LibPNG"
    "${SOURCE_PATH}/Source/LibTIFF4"
    "${SOURCE_PATH}/Source/ZLib"
    "${SOURCE_PATH}/Source/LibOpenJPEG"
    "${SOURCE_PATH}/Source/LibJXR"
    "${SOURCE_PATH}/Source/LibWebP"
    "${SOURCE_PATH}/Source/LibRawLite"
    "${SOURCE_PATH}/Source/OpenEXR"
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS_DEBUG
        -DINSTALL_HEADERS=OFF
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup()

vcpkg_copy_pdbs()

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/license-fi.txt")
