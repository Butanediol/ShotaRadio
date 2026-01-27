cmake_minimum_required(VERSION 3.16)
project(shotaradio VERSION 1.0.0 LANGUAGES C)

option(SHOTARADIO_BUILD_CLI "Build command-line tool" ON)
option(SHOTARADIO_BUILD_EXAMPLES "Build example programs" ON)
option(SHOTARADIO_STATIC_DEPS "Statically link FFmpeg and FFTW" OFF)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED
    libavcodec libavformat libavutil libswresample libswscale)
pkg_check_modules(FFTW3 REQUIRED fftw3)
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

# Set up library linking based on static/dynamic preference
if(SHOTARADIO_STATIC_DEPS)
    set(SHOTARADIO_LIBS
        ${FFMPEG_STATIC_LIBRARIES}
        ${FFTW3_STATIC_LIBRARIES}
        Threads::Threads m
    )
    set(SHOTARADIO_LDFLAGS
        ${FFMPEG_STATIC_LDFLAGS_OTHER}
        ${FFTW3_STATIC_LDFLAGS_OTHER}
    )
    set(SHOTARADIO_INCLUDE_DIRS
        ${FFMPEG_INCLUDE_DIRS}
        ${FFTW3_INCLUDE_DIRS}
    )
    set(SHOTARADIO_LIBRARY_DIRS
        ${FFMPEG_LIBRARY_DIRS}
        ${FFTW3_LIBRARY_DIRS}
    )
else()
    set(SHOTARADIO_LIBS
        ${FFMPEG_LIBRARIES}
        ${FFTW3_LIBRARIES}
        Threads::Threads m
    )
    set(SHOTARADIO_LDFLAGS "")
    set(SHOTARADIO_INCLUDE_DIRS
        ${FFMPEG_INCLUDE_DIRS}
        ${FFTW3_INCLUDE_DIRS}
    )
    set(SHOTARADIO_LIBRARY_DIRS
        ${FFMPEG_LIBRARY_DIRS}
        ${FFTW3_LIBRARY_DIRS}
    )
endif()

# Shared library for external use
add_library(shotaradio SHARED ${SHOTARADIO_SOURCES})
target_include_directories(shotaradio ${SHOTARADIO_INCLUDES} PRIVATE ${SHOTARADIO_INCLUDE_DIRS})
target_link_directories(shotaradio PUBLIC ${SHOTARADIO_LIBRARY_DIRS})
target_link_libraries(shotaradio PUBLIC ${SHOTARADIO_LIBS})
target_link_options(shotaradio PUBLIC ${SHOTARADIO_LDFLAGS})
set_target_properties(shotaradio PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)

# Static library for CLI
add_library(shotaradio_static STATIC ${SHOTARADIO_SOURCES})
target_include_directories(shotaradio_static ${SHOTARADIO_INCLUDES} PRIVATE ${SHOTARADIO_INCLUDE_DIRS})
target_link_directories(shotaradio_static PUBLIC ${SHOTARADIO_LIBRARY_DIRS})
target_link_libraries(shotaradio_static PUBLIC ${SHOTARADIO_LIBS})
target_link_options(shotaradio_static PUBLIC ${SHOTARADIO_LDFLAGS})

if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE shotaradio_static)
endif()
