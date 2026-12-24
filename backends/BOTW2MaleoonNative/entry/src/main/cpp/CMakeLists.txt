cmake_minimum_required(VERSION 3.5.0)
project(botwrecomp)

set(BOTWRECOMP_SDL_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../prepared/botwrecomp/sdl-ohos/lib/libSDL3.so" CACHE FILEPATH "prebuilt libSDL3.so for OHOS")
set(BOTWRECOMP_SDL_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../prepared/botwrecomp/sdl-ohos/include" CACHE PATH "SDL3 include dir (contains SDL3/SDL.h)")
if(NOT EXISTS "${BOTWRECOMP_SDL_LIB}")
    message(FATAL_ERROR "BOTWRECOMP_SDL_LIB missing: ${BOTWRECOMP_SDL_LIB} (run scripts/build_sdl_ohos.ps1)")
endif()

set(BOTWRECOMP_STAGE "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../work/botwrecomp-ohos/src")
set(BOTWRECOMP_VPX "${CMAKE_CURRENT_SOURCE_DIR}/../../../../prebuilt-ohos/native-vpx/ohos")

# ArkTS-facing module libbotwrecomp.so: touches the runtime through dlsym(RTLD_NOLOAD) and carries the movie
# self-test helper (same WebM demuxer + OH_VideoDecoder/libvpx stack as runtime/hle/movie.c).
add_library(botwrecomp SHARED
    botw_napi.cpp
    movie_selftest.c
    "${BOTWRECOMP_STAGE}/runtime/hle/movie_webm.c"
    "${BOTWRECOMP_STAGE}/runtime/hle/movie_ohdec.c")
target_include_directories(botwrecomp PRIVATE
    "${BOTWRECOMP_SDL_INCLUDE}"
    "${BOTWRECOMP_STAGE}/runtime"
    "${BOTWRECOMP_STAGE}/runtime/hle"
    "${BOTWRECOMP_STAGE}/compat"
    "${BOTWRECOMP_VPX}/include")
target_link_libraries(botwrecomp PUBLIC
    "${BOTWRECOMP_SDL_LIB}"
    "${BOTWRECOMP_VPX}/lib/libvpx.a"
    native_media_vdec
    native_media_codecbase
    native_media_core
    libace_napi.z.so)

# SDL's OpenHarmony startup dlopen()s libmain.so and calls SDL_AppInit/Iterate/Event/Quit. The real runtime
# (BOTWRecompAndroid built for OHOS by scripts/build_ohos_runtime.ps1) is copied over this placeholder.
add_library(main SHARED main_stub.c)
target_include_directories(main PRIVATE "${BOTWRECOMP_SDL_INCLUDE}")
target_link_libraries(main PRIVATE "${BOTWRECOMP_SDL_LIB}" vulkan)
set(BOTWRECOMP_RUNTIME_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../work/botwrecomp-ohos/libmain.so" CACHE FILEPATH "BOTWRecomp runtime libmain.so to package")
if(EXISTS "${BOTWRECOMP_RUNTIME_LIB}")
    set_property(SOURCE main_stub.c APPEND PROPERTY OBJECT_DEPENDS "${BOTWRECOMP_RUNTIME_LIB}")
    add_custom_command(TARGET main POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BOTWRECOMP_RUNTIME_LIB}" "$<TARGET_FILE:main>")
endif()