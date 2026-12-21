cmake_minimum_required(VERSION 3.22.1)
project(webos_loader C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

include(FetchContent)

# SDL2
set(SDL_SHARED ON CACHE BOOL "Build shared SDL library" FORCE)
set(SDL_STATIC OFF CACHE BOOL "Build static SDL library" FORCE)
set(SDL_TEST OFF CACHE BOOL "Build SDL tests" FORCE)
set(SDL_SENSOR OFF CACHE BOOL "Disable SDL sensor" FORCE)
set(SDL_AAUDIO OFF CACHE BOOL "Disable AAudio to avoid Samsung/Snapdragon MMAP crackling" FORCE)
set(SDL_OPENSLES OFF CACHE BOOL "Disable OpenSLES to use AudioTrack" FORCE)

FetchContent_Declare(
    SDL2
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-2.30.8
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(SDL2)

# SDL2_mixer
set(SDL2MIXER_WAVPACK OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_OPUS OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_FLAC OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MOD OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MIDI OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_VORBIS OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MP3_MINIMP3 ON CACHE BOOL "" FORCE)
set(SDL2MIXER_WAV ON CACHE BOOL "" FORCE)
set(SDL2MIXER_VENDORED ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL2_mixer
    GIT_REPOSITORY https://github.com/libsdl-org/SDL_mixer.git
    GIT_TAG release-2.8.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(SDL2_mixer)

# libpng
set(PNG_SHARED ON CACHE BOOL "" FORCE)
set(PNG_STATIC OFF CACHE BOOL "" FORCE)
set(PNG_TESTS OFF CACHE BOOL "" FORCE)
set(PNG_TOOLS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    libpng
    GIT_REPOSITORY https://github.com/glennrp/libpng.git
    GIT_TAG v1.6.40
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(libpng)

# Optional dynarmic A32 JIT backend for 64-bit emulation builds (arm64-v8a / x86_64)
set(WEBOS_LOADER_SOURCES
    loader.c
    webos_bridge.c
    cJSON.c
)

set(WEBOS_USE_DYNARMIC OFF)
if(ANDROID_ABI STREQUAL "arm64-v8a" OR ANDROID_ABI STREQUAL "x86_64")
    set(WEBOS_USE_DYNARMIC ON)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
    set(DYNARMIC_IGNORE_ASSERTS ON CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
    set(DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
    if(NOT Boost_INCLUDE_DIR AND EXISTS "/usr/include/boost/version.hpp")
        set(WEBOS_BOOST_ONLY_INC "${CMAKE_BINARY_DIR}/boost_only_inc")
        file(MAKE_DIRECTORY "${WEBOS_BOOST_ONLY_INC}")
        file(CREATE_LINK "/usr/include/boost" "${WEBOS_BOOST_ONLY_INC}/boost" SYMBOLIC)
        set(Boost_INCLUDE_DIR "${WEBOS_BOOST_ONLY_INC}" CACHE PATH "" FORCE)
    endif()

    FetchContent_Declare(
        dynarmic
        GIT_REPOSITORY https://github.com/azahar-emu/dynarmic.git
        GIT_TAG master
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(dynarmic)
    if(Boost_INCLUDE_DIR)
        target_include_directories(dynarmic SYSTEM PUBLIC "$<BUILD_INTERFACE:${Boost_INCLUDE_DIR}>")
    endif()
    list(APPEND WEBOS_LOADER_SOURCES emu_dynarmic.cpp)
endif()

# Loader library
add_library(webos_loader SHARED ${WEBOS_LOADER_SOURCES})

if(WEBOS_USE_DYNARMIC)
    target_compile_definitions(webos_loader PRIVATE WEBOS_USE_DYNARMIC=1)
    target_link_libraries(webos_loader dynarmic)
endif()

target_include_directories(webos_loader PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SDL2_SOURCE_DIR}/include
    ${SDL2_mixer_SOURCE_DIR}/include
    ${libpng_SOURCE_DIR}
    ${libpng_BINARY_DIR}
)

target_link_libraries(webos_loader
    SDL2
    SDL2_mixer
    png_shared
    GLESv2
    EGL
    log
    android
    z
    dl
    m
)
