cmake_minimum_required(VERSION 3.16)
project(shotaradio VERSION 1.0.0 LANGUAGES C)

option(SHOTARADIO_BUILD_CLI "Build command-line tool" ON)
option(SHOTARADIO_BUILD_EXAMPLES "Build example programs" ON)
option(SHOTARADIO_BUILD_TESTS "Build regression tests" OFF)
option(SHOTARADIO_BUILD_SHARED "Build the shared library" ON)
option(SHOTARADIO_STATIC_DEPS "Link dependencies from static archives" OFF)
option(SHOTARADIO_USE_LIBCURL "Use libcurl for HTTPS lyrics fetching when available" ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(PkgConfig REQUIRED)
if(SHOTARADIO_STATIC_DEPS)
    set(PKG_CONFIG_USE_STATIC_LIBS ON)
endif()
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec libavformat libavutil libswresample libswscale)
pkg_check_modules(FFTW3 REQUIRED IMPORTED_TARGET fftw3)
pkg_check_modules(FFTW3F REQUIRED IMPORTED_TARGET fftw3f)
set(FONT_MODULES freetype2>=2.10)
if(NOT WIN32 AND NOT APPLE)
    list(PREPEND FONT_MODULES fontconfig)
endif()
pkg_check_modules(FONTS REQUIRED IMPORTED_TARGET ${FONT_MODULES})
find_package(Threads REQUIRED)

set(SHOTARADIO_SOURCES
    src/shotaradio.c
    src/sr_audio.c
    src/sr_fft.c
    src/sr_tempo.c
    src/sr_lyrics.c
    src/sr_render.c
    src/sr_font.c
    src/sr_muxer.c
    src/sr_playlist.c
    src/sr_utils.c
    src/sr_color.c
)

# Compile once for both libraries, including the bundled stb implementations.
add_library(shotaradio_objects OBJECT ${SHOTARADIO_SOURCES})
set_target_properties(shotaradio_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(shotaradio_objects PRIVATE SHOTARADIO_BUILDING)
target_include_directories(shotaradio_objects
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/deps)
set(SHOTARADIO_SYSTEM_LIBS Threads::Threads)
if(WIN32)
    list(APPEND SHOTARADIO_SYSTEM_LIBS winhttp dwrite user32)
    target_compile_definitions(shotaradio_objects PRIVATE SR_HAVE_WINHTTP=1)
else()
    list(APPEND SHOTARADIO_SYSTEM_LIBS m)
    if(APPLE)
        list(APPEND SHOTARADIO_SYSTEM_LIBS "-framework CoreText" "-framework CoreFoundation")
    endif()
    if(SHOTARADIO_USE_LIBCURL AND NOT SHOTARADIO_STATIC_DEPS)
        pkg_check_modules(LIBCURL IMPORTED_TARGET libcurl)
        if(LIBCURL_FOUND)
            target_link_libraries(shotaradio_objects PUBLIC PkgConfig::LIBCURL)
            target_compile_definitions(shotaradio_objects PRIVATE SR_HAVE_LIBCURL=1)
        endif()
    endif()
endif()

if(SHOTARADIO_STATIC_DEPS)
    function(shotaradio_static_pkg target prefix)
        add_library(${target} INTERFACE)
        target_include_directories(${target} INTERFACE ${${prefix}_STATIC_INCLUDE_DIRS})
        foreach(directory IN LISTS ${prefix}_STATIC_LIBRARY_DIRS)
            if(IS_DIRECTORY "${directory}")
                target_link_directories(${target} INTERFACE "${directory}")
            endif()
        endforeach()

        foreach(item IN LISTS ${prefix}_STATIC_LIBRARIES)
            if(item MATCHES "^-framework ")
                target_link_options(${target} INTERFACE "SHELL:${item}")
            elseif(item MATCHES "^-")
                target_link_options(${target} INTERFACE "${item}")
            else()
                set(saved_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
                set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
                unset(static_library CACHE)
                unset(static_library)
                find_library(static_library
                    NAMES ${item}
                    PATHS ${${prefix}_STATIC_LIBRARY_DIRS}
                    NO_DEFAULT_PATH)
                set(CMAKE_FIND_LIBRARY_SUFFIXES ${saved_suffixes})
                if(static_library)
                    target_link_libraries(${target} INTERFACE "${static_library}")
                else()
                    target_link_libraries(${target} INTERFACE "${item}")
                endif()
            endif()
        endforeach()

        if(${prefix}_STATIC_LDFLAGS_OTHER)
            target_link_options(${target} INTERFACE ${${prefix}_STATIC_LDFLAGS_OTHER})
        endif()
    endfunction()

    shotaradio_static_pkg(shotaradio_ffmpeg_static FFMPEG)
    shotaradio_static_pkg(shotaradio_fftw_static FFTW3)
    shotaradio_static_pkg(shotaradio_fftwf_static FFTW3F)
    shotaradio_static_pkg(shotaradio_fonts_static FONTS)
    set(SHOTARADIO_DEPENDENCY_TARGETS
        shotaradio_ffmpeg_static
        shotaradio_fftw_static
        shotaradio_fftwf_static
        shotaradio_fonts_static)
else()
    set(SHOTARADIO_DEPENDENCY_TARGETS
        PkgConfig::FFMPEG
        PkgConfig::FFTW3
        PkgConfig::FFTW3F
        PkgConfig::FONTS)
endif()

target_link_libraries(shotaradio_objects PUBLIC
    ${SHOTARADIO_DEPENDENCY_TARGETS} ${SHOTARADIO_SYSTEM_LIBS})

add_library(shotaradio_static STATIC)
target_compile_definitions(shotaradio_static INTERFACE SHOTARADIO_STATIC)
if(SHOTARADIO_BUILD_SHARED)
    add_library(shotaradio SHARED)
    set(SHOTARADIO_LIBRARY_TARGETS shotaradio shotaradio_static)
else()
    set(SHOTARADIO_LIBRARY_TARGETS shotaradio_static)
endif()
foreach(target ${SHOTARADIO_LIBRARY_TARGETS})
    target_link_libraries(${target} PUBLIC shotaradio_objects)
endforeach()
if(TARGET shotaradio)
    set_target_properties(shotaradio PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)
endif()

if(SHOTARADIO_BUILD_CLI)
    add_executable(shotaradio-cli tools/shotaradio-cli.c)
    target_link_libraries(shotaradio-cli PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_EXAMPLES)
    add_executable(simple_stream examples/simple_stream.c)
    target_link_libraries(simple_stream PRIVATE shotaradio_static)
endif()

if(SHOTARADIO_BUILD_TESTS)
    enable_testing()
    add_executable(font_fallback tests/font_fallback.c)
    target_include_directories(font_fallback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(font_fallback PRIVATE shotaradio_static)
    add_test(NAME font_fallback COMMAND font_fallback)
endif()
