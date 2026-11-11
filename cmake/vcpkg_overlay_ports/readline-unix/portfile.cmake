set(filename readline-${VERSION}.tar.gz)
vcpkg_download_distfile(
    ARCHIVE
    URLS
        "https://ftpmirror.gnu.org/gnu/readline/${filename}"
        "https://ftp.gnu.org/gnu/readline/${filename}"
    FILENAME "${filename}"
    SHA512 513002753dcf5db9213dbbb61d51217245f6a40d33b1dd45238e8062dfa8eef0c890b87a5548e11db959e842724fb572c4d3d7fb433773762a63c30efe808344
)

vcpkg_extract_source_archive(SOURCE_PATH
    ARCHIVE "${ARCHIVE}"
    PATCHES
        # Official GNU readline 8.3 patches, converted to unified diffs
        readline83-001.patch
        readline83-002.patch
        readline83-003.patch
        readline83-004.patch
        readline83-005.patch
        readline83-006.patch
)

vcpkg_make_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        --with-curses=yes
        --disable-install-examples
        # configure probes termcap, tinfo, curses, ncursesw, ncurses in that order and on macOS
        # it hits the system libcurses first, making readline.pc require a non-existent
        # ncurses.pc. The vcpkg ncurses port only ships libncursesw, so force it.
        bash_cv_termcap_lib=libncursesw
)
vcpkg_make_install()
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/share"
    "${CURRENT_PACKAGES_DIR}/tools"
)

# Install a Find module so SDKlib can locate readline without pkg-config.
# The ncurses .pc file carries build-time LDFLAGS (e.g. -mmacosx-version-min on macOS)
# that must not leak into consumers.
configure_file("${CMAKE_CURRENT_LIST_DIR}/FindReadline-unix.cmake.in" "${CURRENT_PACKAGES_DIR}/share/${PORT}/FindReadline-unix.cmake" @ONLY)
file(COPY "${CMAKE_CURRENT_LIST_DIR}/vcpkg-cmake-wrapper.cmake" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
