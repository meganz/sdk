set(VCPKG_TARGET_ARCHITECTURE arm)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)

if(PORT MATCHES "ffmpeg")
    # build this library as dynamic (usually because it is LGPL licensed)
    set(VCPKG_LIBRARY_LINKAGE dynamic)
else()
    # build this library statically (much simpler installation, debugging, etc)
	set(VCPKG_LIBRARY_LINKAGE static)
endif()

if(PORT MATCHES "pdfium")
    set(VCPKG_C_FLAGS "${VCPKG_C_FLAGS} -march=armv7-a")
    set(VCPKG_CXX_FLAGS "${VCPKG_CXX_FLAGS} -march=armv7-a")
endif()

set(VCPKG_C_FLAGS "${VCPKG_C_FLAGS} -mfpu=vfp")
set(VCPKG_CXX_FLAGS "${VCPKG_CXX_FLAGS} -mfpu=vfp")

if(PORT STREQUAL "curl")
    # curl >= 8.20 disables NTLM by default, keep proxy authentication parity with 8.14.1.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_ENABLE_NTLM=ON)
endif()
