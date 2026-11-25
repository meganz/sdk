string(REGEX REPLACE "^([0-9]+)[.]([1-9])\$" "\\1.0\\2" MEDIAINFO_VERSION "${VERSION}")
# Pinned to an upstream master commit after v26.10 (merge of PR #2732) to pick up
# the AVI vprp OOM fix (b7f8850607) and related parser hardening (PR #2730).
# Switch back to a release tag once a new upstream release includes them.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO MediaArea/MediaInfoLib
    REF 5f5b0ae59b9f9a3b65bd9b75eeab356536f8218a
    SHA512 bf7e24c1092d76a77ff8b716c98c1ac5a336e6632dbe42938cdb78fe0d4d89fcb8b67e7cd95b7de7ca402c034f773a3664853fb227960359cceb2801c8aa1d87
    HEAD_REF master
    PATCHES
        dependencies.diff
        features.diff
        header-fill-code-level-guard.diff
)
file(REMOVE_RECURSE "${SOURCE_PATH}/Source/ThirdParty/tinyxml2")

vcpkg_find_acquire_program(PKGCONFIG)
set(ENV{PKG_CONFIG} "${PKGCONFIG}")

vcpkg_check_features(OUT_FEATURE_OPTIONS options
    FEATURES
        curl    VCPKG_LOCK_FIND_PACKAGE_CURL
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}/Project/CMake"
    OPTIONS
        ${options}
        -DBUILD_ZENLIB=0
        -DBUILD_ZLIB=0
        -DCMAKE_REQUIRE_FIND_PACKAGE_PkgConfig=1
        # Since 26.05 upstream selects the C++ standard with EnableLatestCXX, which
        # picks the highest one the compiler supports. That makes the build depend
        # on the build machine (GCC 13 selects C++23, other compilers differ).
        # EnableLatestCXX.cmake honours CMAKE_CXX_STANDARD as a documented override;
        # pin it to match the SDK (cmake/modules/configuration.cmake).
        -DCMAKE_CXX_STANDARD=17
)
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME mediainfolib)
vcpkg_fixup_pkgconfig()
if(NOT VCPKG_BUILD_TYPE AND VCPKG_TARGET_IS_WINDOWS)
    vcpkg_replace_string("${CURRENT_PACKAGES_DIR}/debug/lib/pkgconfig/libmediainfo.pc" " -lmediainfo" " -lmediainfod")
endif()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/LICENSE"
    "${SOURCE_PATH}/Source/ThirdParty/aes-gladman/aes.h"
    "${SOURCE_PATH}/Source/ThirdParty/sha1-gladman/sha1.h"
    "${SOURCE_PATH}/Source/ThirdParty/sha2-gladman/sha2.h"
    "${SOURCE_PATH}/Source/ThirdParty/hmac-gladman/hmac.h"
    "${SOURCE_PATH}/Source/ThirdParty/md5/md5.c"
    "${SOURCE_PATH}/Source/ThirdParty/tfsxml/tfsxml.h"
    "${SOURCE_PATH}/Source/ThirdParty/fmt/format.h"
    "${SOURCE_PATH}/Source/ThirdParty/base64/base64.h"
)
