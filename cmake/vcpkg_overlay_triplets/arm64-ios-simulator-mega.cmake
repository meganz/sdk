set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME iOS)

set(VCPKG_OSX_DEPLOYMENT_TARGET 15.0)
set(VCPKG_OSX_SYSROOT iphonesimulator)

# vcpkg-make maps both iOS and macOS to "<arch>-apple-darwin", so on an Apple
# Silicon build host --host and --build come out identical and autoconf does not
# enter cross-compilation mode (microsoft/vcpkg#52351). Keep the darwin OS name
# so configure scripts that branch on *-apple-darwin* (e.g. ICU's platform
# detection) still match, and rely on the version suffix to differ from --build.
set(VCPKG_MAKE_BUILD_TRIPLET "--host=aarch64-apple-darwin20")

if(PORT STREQUAL "curl")
    # curl >= 8.20 disables NTLM by default, keep proxy authentication parity with 8.14.1.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_ENABLE_NTLM=ON)
endif()
