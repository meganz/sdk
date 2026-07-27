find_package(Java REQUIRED)
find_package(SWIG 4.0 REQUIRED) # 4.x to support the -doxygen option
include(UseSWIG)

# Set the output directory for generated Java files
set(JAVA_OUTPUT_DIR ${CMAKE_BINARY_DIR}/bindings/java/nz/mega/sdk)

# Define the interface file and its properties
set(SWIG_INTERFACE_FILE ${CMAKE_CURRENT_LIST_DIR}/../megaapi.i)
set_source_files_properties(${SWIG_INTERFACE_FILE} PROPERTIES
    CPLUSPLUS ON
)

# Set SWIG flags for generating Java code
if(ENABLE_SYNC)
    list(APPEND ADDITIONAL_SDK_SWIG_DEFINES -DENABLE_SYNC)
endif()

if(USE_LIBUV)
    list(APPEND ADDITIONAL_SDK_SWIG_DEFINES -DHAVE_LIBUV)
endif()

if(ENABLE_CHAT)
    list(APPEND ADDITIONAL_SDK_SWIG_DEFINES -DENABLE_CHAT)
endif()

if(ENABLE_LOG_PERFORMANCE)
    list(APPEND ADDITIONAL_SDK_SWIG_DEFINES -DENABLE_LOG_PERFORMANCE)
endif()

set(CMAKE_SWIG_FLAGS
    -c++
    -doxygen
    -package "nz.mega.sdk"
    ${ADDITIONAL_SDK_SWIG_DEFINES}
    -I${CMAKE_CURRENT_LIST_DIR}/../../include
)

set(SDKLIB_ANDROID_LIBRARY_TYPE USE_BUILD_SHARED_LIBS)
if(ENABLE_SDKLIB_ANDROID_DYNAMIC_LIBRARY)
    set(SDKLIB_ANDROID_LIBRARY_TYPE SHARED)
endif()

# Generate java binding files
swig_add_library(SDKJavaBindings
    TYPE ${SDKLIB_ANDROID_LIBRARY_TYPE}
    LANGUAGE java
    SOURCES ${SWIG_INTERFACE_FILE}
    OUTPUT_DIR ${JAVA_OUTPUT_DIR}
)

if (ENABLE_SDKLIB_ANDROID_DYNAMIC_LIBRARY)
    # Rename when a single dynamic library is produced
    set_target_properties(SDKJavaBindings PROPERTIES
      OUTPUT_NAME "mega" # libmega.so
    )
endif()

set_target_properties(SDKJavaBindings PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)

# For Android we do not need JNI
if(ANDROID)
    set(JNI_INCLUDE_DIRS
        ${ANDROID_NDK_HOME}/sysroot/usr/include
        ${ANDROID_NDK_HOME}/sysroot/usr/include/${ANDROID_ABI}
    )
else()
    find_package(JNI REQUIRED)
endif()

# If the library needs JNI_OnLoad
if(SDKLIB_STANDALONE AND (BUILD_SHARED_LIBS OR ENABLE_SDKLIB_ANDROID_DYNAMIC_LIBRARY))
    message(STATUS "JNI_OnLoad will be available in the SDK bindings dynamic library.")
    target_compile_definitions(SDKJavaBindings
        PRIVATE
        SDKLIB_ONLOAD
    )
endif()

target_include_directories(SDKJavaBindings
    PRIVATE
    ${Java_INCLUDE_DIRS}
    ${JNI_INCLUDE_DIRS}
    ${JAVA_OUTPUT_DIR}
)

target_link_libraries(SDKJavaBindings
    PRIVATE
    MEGA::SDKlib
)

# Compile Java code
add_custom_command(TARGET SDKJavaBindings POST_BUILD
    COMMAND ${Java_JAVAC_EXECUTABLE} -d ${JAVA_OUTPUT_DIR} -cp ${JAVA_OUTPUT_DIR} ${JAVA_OUTPUT_DIR}/*.java
    COMMENT "Compiling Java classes..."
)
