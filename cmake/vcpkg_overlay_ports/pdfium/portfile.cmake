
# From V8 port file in vcpkg repo: https://github.com/microsoft/vcpkg/blob/master/ports/v8/portfile.cmake
function(pdfium_from_git)
    set(pdfiumArgs DESTINATION URL REF SOURCE)
    cmake_parse_arguments(pdfium "" "${pdfiumArgs}" "" ${ARGN})

    if(EXISTS ${pdfium_SOURCE}/${pdfium_DESTINATION})
        vcpkg_execute_required_process(
            COMMAND ${GIT} reset --hard
            WORKING_DIRECTORY ${pdfium_SOURCE}/${pdfium_DESTINATION}
            LOGNAME build-${TARGET_TRIPLET})
    else()
        vcpkg_execute_required_process(
            COMMAND ${GIT} clone ${pdfium_URL} ${pdfium_DESTINATION}
            WORKING_DIRECTORY ${pdfium_SOURCE}
            LOGNAME build-${TARGET_TRIPLET})
        vcpkg_execute_required_process(
            COMMAND ${GIT} fetch --depth 1 origin ${pdfium_REF}
            WORKING_DIRECTORY ${pdfium_SOURCE}/${pdfium_DESTINATION}
            LOGNAME build-${TARGET_TRIPLET})
        vcpkg_execute_required_process(
            COMMAND ${GIT} checkout FETCH_HEAD
            WORKING_DIRECTORY ${pdfium_SOURCE}/${pdfium_DESTINATION}
            LOGNAME build-${TARGET_TRIPLET})
    endif()
endfunction()

vcpkg_find_acquire_program(GIT)

# Head of the chromium/8078 release branch (Chrome 156 stable).
# When bumping: take the new revision from https://pdfium.googlesource.com/pdfium/+refs
# (branch chromium/NNNN of the current Chrome stable), update the sub-repository
# revisions below from the DEPS file of that revision, then regenerate the source
# list in CMakeLists.txt with generate_sources.py (see its header for the steps).
vcpkg_from_git(
    OUT_SOURCE_PATH SOURCE_PATH
    URL https://pdfium.googlesource.com/pdfium.git
    REF fa4d5f8fbd89ea07273529daf9fd24fe1c7f6b9a # chromium/8078
    PATCHES
        msvc-support.patch # Upstream only supports clang-cl on Windows; restore the cl.exe code paths.
)

message(STATUS "Working on submodules and other dependencies...")

# Sub-repositories: the revisions are the ones in the pdfium DEPS file.

pdfium_from_git(
    DESTINATION build
    URL https://chromium.googlesource.com/chromium/src/build.git
    REF 2cd94c0abeada712aeea6906d99021913c9fc28d  # DEPS field 'build_revision'. Only build/build_config.h is used.
    SOURCE ${SOURCE_PATH}
)

pdfium_from_git(
    DESTINATION third_party/abseil-cpp
    URL https://chromium.googlesource.com/chromium/src/third_party/abseil-cpp.git
    REF 435e7d977fb36fb47854a4c552c0706dad0bd7cf  # DEPS field 'abseil_revision'
    SOURCE ${SOURCE_PATH}
)

pdfium_from_git(
    DESTINATION third_party/fast_float/src
    URL https://chromium.googlesource.com/external/github.com/fastfloat/fast_float.git
    REF 34164f547b7df3f5d794ff67e9f885c36819ebfc  # DEPS field 'fast_float_revision'
    SOURCE ${SOURCE_PATH}
)

pdfium_from_git(
    DESTINATION third_party/dragonbox/src
    URL https://chromium.googlesource.com/external/github.com/jk-jeon/dragonbox.git
    REF beeeef91cf6fef89a4d4ba5e95d47ca64ccb3a44  # DEPS field 'dragonbox_revision'
    SOURCE ${SOURCE_PATH}
)

vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

file(COPY ${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt DESTINATION ${SOURCE_PATH})

vcpkg_cmake_configure(
  SOURCE_PATH "${SOURCE_PATH}"
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME pdfium CONFIG_PATH share/pdfium)

set(PDFIUM_PREFIX ${CURRENT_PACKAGES_DIR})

include(CMakePackageConfigHelpers)
configure_package_config_file(${CMAKE_CURRENT_LIST_DIR}/Config.cmake.in
    "${CURRENT_PACKAGES_DIR}/share/pdfium/pdfiumConfig.cmake"
    INSTALL_DESTINATION share/pdfium
    )

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
file(INSTALL ${SOURCE_PATH}/LICENSE DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}/" RENAME copyright)
