cmake_minimum_required(VERSION 3.16)
project(shotaradio VERSION 1.0.0 LANGUAGES C)

option(SHOTARADIO_BUILD_CLI "Build command-line tool" ON)
option(SHOTARADIO_BUILD_EXAMPLES "Build example programs" ON)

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
pkg_check_modules(FFTW3F REQUIRED IMPORTED_TARGET fftw3f)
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
    PkgConfig::FFMPEG PkgConfig::FFTW3 PkgConfig::FFTW3F Threads::Threads m)

add_library(shotaradio SHARED)
add_library(shotaradio_static STATIC)
foreach(target shotaradio shotaradio_static)
    target_link_libraries(${target} PUBLIC shotaradio_objects)
endforeach()
set_target_properties(shotaradio PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)

if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE shotaradio_static)
endif()
