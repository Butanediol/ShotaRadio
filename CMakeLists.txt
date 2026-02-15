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

set(SHOTARADIO_INCLUDES
    PUBLIC ${CMAKE_SOURCE_DIR}/include
    PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/deps
)

set(SHOTARADIO_LIBS
    PkgConfig::FFMPEG PkgConfig::FFTW3 Threads::Threads m
)

# Shared library for external use
add_library(shotaradio SHARED ${SHOTARADIO_SOURCES})
target_include_directories(shotaradio ${SHOTARADIO_INCLUDES})
target_link_libraries(shotaradio PUBLIC ${SHOTARADIO_LIBS})
set_target_properties(shotaradio PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)

# Static library for CLI
add_library(shotaradio_static STATIC ${SHOTARADIO_SOURCES})
target_include_directories(shotaradio_static ${SHOTARADIO_INCLUDES})
target_link_libraries(shotaradio_static PUBLIC ${SHOTARADIO_LIBS})

if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE shotaradio_static)
endif()
