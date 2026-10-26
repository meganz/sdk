set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)

set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
set(VCPKG_OSX_ARCHITECTURES arm64)
set(VCPKG_OSX_DEPLOYMENT_TARGET 11.1)
# Build every port against the macOS SDK (-isysroot). Without it Apple clang searches
# /usr/local/include before the -isystem directories of vcpkg_installed, so any stray
# library in /usr/local (e.g. an old OpenSSL) silently shadows the vcpkg one.
set(VCPKG_OSX_SYSROOT macosx)

if(PORT MATCHES "ffmpeg")
    # build this library as dynamic (usually because it is LGPL licensed)
    set(VCPKG_LIBRARY_LINKAGE dynamic)
else()
    # build this library statically (much simpler installation, debugging, etc)
	set(VCPKG_LIBRARY_LINKAGE static)
endif()

set(_macos_version_min_flag "-mmacosx-version-min=${VCPKG_OSX_DEPLOYMENT_TARGET}")

set(VCPKG_C_FLAGS "${VCPKG_C_FLAGS} ${_macos_version_min_flag}")
set(VCPKG_CXX_FLAGS "${VCPKG_CXX_FLAGS} ${_macos_version_min_flag}")
set(VCPKG_LINKER_FLAGS "${VCPKG_LINKER_FLAGS} ${_macos_version_min_flag}")


if(PORT STREQUAL "curl")
    # curl >= 8.20 disables NTLM by default, keep proxy authentication parity with 8.14.1.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_ENABLE_NTLM=ON)
endif()
