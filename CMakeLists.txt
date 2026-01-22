cmake_minimum_required(VERSION 3.16)
project(shotaradio VERSION 1.0.0 LANGUAGES C)

# Options
option(SHOTARADIO_BUILD_CLI "Build command-line tool" ON)
option(SHOTARADIO_BUILD_EXAMPLES "Build example programs" ON)
option(SHOTARADIO_BUILD_TESTS "Build tests" OFF)
option(SHOTARADIO_SHARED "Build shared library" ON)
option(SHOTARADIO_STATIC "Build static library" ON)

# C standard
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Compiler warnings
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# Find required packages
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec
    libavformat
    libavutil
    libswresample
    libswscale
)
pkg_check_modules(FFTW3 REQUIRED IMPORTED_TARGET fftw3)

# pthreads for thread support
find_package(Threads REQUIRED)

# Library sources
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

# Common include directories and link libraries
function(configure_shotaradio_target target)
    target_include_directories(${target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/deps
    )
    target_link_libraries(${target}
        PUBLIC
            PkgConfig::FFMPEG
            PkgConfig::FFTW3
            Threads::Threads
            m  # math library
    )
endfunction()

# Shared library
if(SHOTARADIO_SHARED)
    add_library(shotaradio SHARED ${SHOTARADIO_SOURCES})
    configure_shotaradio_target(shotaradio)
    target_compile_definitions(shotaradio PRIVATE SHOTARADIO_BUILDING)
    set_target_properties(shotaradio PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION 1
        C_VISIBILITY_PRESET hidden
    )
endif()

# Static library
if(SHOTARADIO_STATIC)
    add_library(shotaradio_static STATIC ${SHOTARADIO_SOURCES})
    configure_shotaradio_target(shotaradio_static)
    target_compile_definitions(shotaradio_static PRIVATE SHOTARADIO_BUILDING)
    set_target_properties(shotaradio_static PROPERTIES
        OUTPUT_NAME shotaradio
    )
endif()

# Determine which library to link against for tools/examples
if(SHOTARADIO_SHARED)
    set(SHOTARADIO_LINK_TARGET shotaradio)
elseif(SHOTARADIO_STATIC)
    set(SHOTARADIO_LINK_TARGET shotaradio_static)
endif()

# CLI tool
if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE ${SHOTARADIO_LINK_TARGET})
endif()

# Examples
if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE ${SHOTARADIO_LINK_TARGET})
endif()

# Tests
if(SHOTARADIO_BUILD_TESTS)
    enable_testing()
    # Add test executables here
endif()

# Installation
include(GNUInstallDirs)

if(SHOTARADIO_SHARED)
    install(TARGETS shotaradio
        EXPORT shotaradioTargets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

if(SHOTARADIO_STATIC)
    install(TARGETS shotaradio_static
        EXPORT shotaradioTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()

install(DIRECTORY include/shotaradio
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

if(SHOTARADIO_BUILD_CLI)
    install(TARGETS shotaradio-cli
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

# Export targets
install(EXPORT shotaradioTargets
    FILE shotaradioTargets.cmake
    NAMESPACE shotaradio::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/shotaradio
)

# pkg-config file
configure_file(
    ${CMAKE_SOURCE_DIR}/cmake/shotaradio.pc.in
    ${CMAKE_BINARY_DIR}/shotaradio.pc
    @ONLY
)
install(FILES ${CMAKE_BINARY_DIR}/shotaradio.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
