cmake_minimum_required(VERSION 3.16)
project(shotaradio VERSION 1.0.0 LANGUAGES C)

option(SHOTARADIO_BUILD_CLI "Build command-line tool" ON)
option(SHOTARADIO_BUILD_EXAMPLES "Build example programs" ON)
option(SHOTARADIO_BUILD_SHARED "Build the shared library" ON)
option(SHOTARADIO_STATIC_DEPS "Link static FFmpeg and FFTW dependencies" OFF)

if(SHOTARADIO_STATIC_DEPS)
    # PKG_CONFIG_ARGN is supported starting with CMake 3.22.
    cmake_minimum_required(VERSION 3.22)
    set(PKG_CONFIG_ARGN --static)
    if(NOT APPLE)
        set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
    endif()
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec libavformat libavutil libswresample libswscale)
pkg_check_modules(FFTW3 REQUIRED IMPORTED_TARGET fftw3)
if(APPLE AND SHOTARADIO_STATIC_DEPS)
    # Cached FindPkgConfig results can retain framework pairs in link options.
    # Group each pair so CMake's option deduplication preserves every -framework.
    get_target_property(ffmpeg_options PkgConfig::FFMPEG INTERFACE_LINK_OPTIONS)
    if(ffmpeg_options)
        string(REGEX REPLACE "-framework;([^;]+)" "SHELL:-framework \\1"
            ffmpeg_options "${ffmpeg_options}")
        set_property(TARGET PkgConfig::FFMPEG PROPERTY INTERFACE_LINK_OPTIONS "${ffmpeg_options}")
    endif()
endif()
if(SHOTARADIO_STATIC_DEPS)
    foreach(library avcodec avformat avutil swresample swscale fftw3)
        # FindPkgConfig falls back to -l<name> when no archive exists. Reject
        # that fallback so a "static" macOS build cannot silently use dylibs.
        set(found_archive OFF)
        foreach(path IN LISTS FFMPEG_LINK_LIBRARIES FFTW3_LINK_LIBRARIES)
            if(path MATCHES "/lib${library}\\.a$")
                set(found_archive ON)
            endif()
        endforeach()
        if(NOT found_archive)
            message(FATAL_ERROR "Static archive for ${library} not found. Use scripts/build-static.sh.")
        endif()
    endforeach()
endif()
find_package(Threads REQUIRED)

set(SHOTARADIO_SOURCES
    src/shotaradio.c
    src/sr_audio.c
    src/sr_fft.c
    src/sr_render.c
    src/sr_muxer.c
    src/sr_playlist.c
    src/sr_utils.c
    src/sr_color.c
)

# Compile once for both libraries, including the bundled stb implementations.
add_library(shotaradio_objects OBJECT ${SHOTARADIO_SOURCES})
set_target_properties(shotaradio_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(shotaradio_objects
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/deps)
target_link_libraries(shotaradio_objects PUBLIC
    PkgConfig::FFMPEG PkgConfig::FFTW3 Threads::Threads m)

add_library(shotaradio_static STATIC)
target_link_libraries(shotaradio_static PUBLIC shotaradio_objects)
if(SHOTARADIO_BUILD_SHARED)
    add_library(shotaradio SHARED)
    target_link_libraries(shotaradio PUBLIC shotaradio_objects)
    set_target_properties(shotaradio PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)
endif()

if(SHOTARADIO_STATIC_DEPS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Apply only to executables, never to a shared-library link.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE shotaradio_static)
endif()
