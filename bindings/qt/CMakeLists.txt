add_library(SDKQtBindings)
add_library(MEGA::SDKQtBindings ALIAS SDKQtBindings)

target_sources(SDKQtBindings
    PRIVATE
    QTMegaEvent.h
    QTMegaGlobalListener.h
    QTMegaListener.h
    QTMegaRequestListener.h
    QTMegaTransferListener.h
    QTMegaApiManager.h

    QTMegaEvent.cpp
    QTMegaGlobalListener.cpp
    QTMegaListener.cpp
    QTMegaRequestListener.cpp
    QTMegaTransferListener.cpp
    QTMegaApiManager.cpp
)

# Activate the meta-object code generator for Qt.
set_target_properties(SDKQtBindings PROPERTIES AUTOMOC ON)

## Required for the Qt generated files, to be able to include other headers
target_include_directories(SDKQtBindings
    PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> # For the top level projects.
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}> # For the external projects.
)

## Build with Qt 6 or Qt 5.
## Use the Qt the parent project has already found, so that the bindings and the application link the same Qt.
## Otherwise, use whichever is found first in CMAKE_PREFIX_PATH.
if(TARGET Qt6::Core)
    set(QT_VERSION_MAJOR 6)
elseif(TARGET Qt5::Core)
    set(QT_VERSION_MAJOR 5)
else()
    find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core)
endif()
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core)
message(STATUS "Building the SDK Qt Bindings with Qt v${Qt${QT_VERSION_MAJOR}_VERSION} from ${Qt${QT_VERSION_MAJOR}_DIR}")

## Not the versionless Qt::Core: it belongs to whichever Qt was found first, which can differ from QT_VERSION_MAJOR.
target_link_libraries(SDKQtBindings
    PRIVATE
    Qt${QT_VERSION_MAJOR}::Core
    MEGA::SDKlib
)

## Qt is a private dependency, so CMake does not check it against the consumer's Qt.
## Declare the Qt major version on the bindings: linking them together with a different Qt is then a configure error.
set_target_properties(SDKQtBindings PROPERTIES INTERFACE_QT_MAJOR_VERSION ${QT_VERSION_MAJOR})
set_property(TARGET SDKQtBindings APPEND PROPERTY COMPATIBLE_INTERFACE_STRING QT_MAJOR_VERSION)

## Adjust compilation flags for warnings and errors ##
target_platform_compile_options(
    TARGET SDKQtBindings
    UNIX $<$<CONFIG:Debug>:-ggdb3> -Wall -Wextra -Wconversion
)

if(ENABLE_CHATLIB_WERROR)
    target_platform_compile_options(
        TARGET SDKQtBindings
        UNIX  $<$<CONFIG:Debug>: -Werror
                                 -Wno-error=deprecated-declarations> # Kept as a warning, do not promote to error.
    )
endif()
