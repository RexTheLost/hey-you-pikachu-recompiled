cmake_minimum_required(VERSION 3.20)

# Hey You, Pikachu! (USA) — recompiled PC build.
# Structure follows Zelda64Recomp (GPL-3.0): N64ModernRuntime + RT64 + SDL2.
# Windows: configure from a VS 2022 x64 dev environment with clang-cl (see tools/build.bat).

project(HeyYouPikachuRecompiled LANGUAGES C CXX)
set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-everything /W4")
endif()

if (WIN32)
    # Opt out of the constexpr mutex constructor to avoid vcredist mismatches.
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR")
    add_compile_definitions(NOMINMAX)
endif()

if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
    cmake_policy(SET CMP0135 NEW)
endif()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

if (ANDROID)
    # Android (arm64, built with the NDK from tools/build_android.sh): SDL2 from source,
    # the game becomes libmain.so, loaded by SDL's Java activity (android/).
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    add_subdirectory(${CMAKE_SOURCE_DIR}/android/third_party/SDL2 ${CMAKE_BINARY_DIR}/SDL2)
    set(HYP_SDL2_INCLUDE ${CMAKE_SOURCE_DIR}/android/third_party/SDL2/include)
    include_directories(${HYP_SDL2_INCLUDE})
    set(RT64_SDL2_INCLUDE_DIRS ${HYP_SDL2_INCLUDE} CACHE STRING "" FORCE)
endif()

set(RT64_STATIC TRUE)
set(RT64_SDL_WINDOW_VULKAN TRUE)
add_compile_definitions(HLSL_CPU)

add_subdirectory(${CMAKE_SOURCE_DIR}/lib/rt64 ${CMAKE_BINARY_DIR}/rt64)
add_subdirectory(${CMAKE_SOURCE_DIR}/lib/N64ModernRuntime)

# whisper.cpp (MIT) — offline speech recognition for the emulated VRU microphone.
# Portable CPU build (AVX2/FMA/F16C, i.e. Haswell or newer), static, no extras.
set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
set(GGML_CCACHE OFF CACHE BOOL "" FORCE)
if (ANDROID)
    set(GGML_OPENMP OFF CACHE BOOL "" FORCE)
    # Every arm64 phone from ~2018 on (the S24 FE included) has dot product + fp16 math.
    set(GGML_CPU_ARM_ARCH "armv8.2-a+dotprod+fp16" CACHE STRING "" FORCE)
endif()
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(WHISPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(WHISPER_BUILD_SERVER OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_SOURCE_DIR}/lib/whisper.cpp ${CMAKE_BINARY_DIR}/whisper EXCLUDE_FROM_ALL)
target_include_directories(rt64 PRIVATE ${CMAKE_BINARY_DIR}/rt64/src)

# RecompiledFuncs — N64Recomp output (regenerate with tools/regen.sh)
add_library(RecompiledFuncs STATIC)
target_compile_options(RecompiledFuncs PRIVATE
    -fno-strict-aliasing
    -Wno-unused-variable
    -Wno-implicit-function-declaration
)
if (MSVC)
    target_compile_options(RecompiledFuncs PRIVATE /FI${CMAKE_SOURCE_DIR}/include/hyp_extra_decls.h)
else()
    target_compile_options(RecompiledFuncs PRIVATE -include ${CMAKE_SOURCE_DIR}/include/hyp_extra_decls.h)
endif()
if (ANDROID)
    # ARM64 has FMA: without this the compiler fuses a*b+c (one rounding instead of two), so the
    # game's float maths drifts from the N64 and from the x86 build.
    target_compile_options(RecompiledFuncs PRIVATE -ffp-contract=off)
endif()
target_include_directories(RecompiledFuncs PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/lib/N64ModernRuntime/ultramodern/include
    ${CMAKE_SOURCE_DIR}/lib/N64ModernRuntime/librecomp/include
    ${CMAKE_SOURCE_DIR}/lib/N64ModernRuntime/N64Recomp/include
)
file(GLOB FUNC_C_SOURCES ${CMAKE_SOURCE_DIR}/RecompiledFuncs/*.c)
file(GLOB FUNC_CXX_SOURCES ${CMAKE_SOURCE_DIR}/RecompiledFuncs/*.cpp)
target_sources(RecompiledFuncs PRIVATE ${FUNC_C_SOURCES} ${FUNC_CXX_SOURCES})

if (ANDROID)
    add_library(HeyYouPikachuRecompiled SHARED)
    set_target_properties(HeyYouPikachuRecompiled PROPERTIES OUTPUT_NAME main)
    target_sources(HeyYouPikachuRecompiled PRIVATE ${CMAKE_SOURCE_DIR}/src/android/android_glue.cpp ${CMAKE_SOURCE_DIR}/src/android/crash_report.cpp)
    target_link_libraries(HeyYouPikachuRecompiled PRIVATE SDL2 android log)
    target_compile_definitions(HeyYouPikachuRecompiled PRIVATE RT64_SDL_WINDOW_VULKAN)
else()
    add_executable(HeyYouPikachuRecompiled)
endif()
target_sources(HeyYouPikachuRecompiled PRIVATE
    ${CMAKE_SOURCE_DIR}/src/main/main.cpp
    ${CMAKE_SOURCE_DIR}/src/main/menu.cpp
    ${CMAKE_SOURCE_DIR}/src/motion_player_window.cpp
    ${CMAKE_SOURCE_DIR}/src/vru/vru_picker.cpp
    ${CMAKE_SOURCE_DIR}/src/main/register_overlays.cpp
    ${CMAKE_SOURCE_DIR}/src/main/rt64_render_context.cpp
    ${CMAKE_SOURCE_DIR}/src/vr/vr_yard.cpp
    ${CMAKE_SOURCE_DIR}/src/game/input.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime_gaps.cpp
    ${CMAKE_SOURCE_DIR}/src/debug_trace.cpp
    ${CMAKE_SOURCE_DIR}/src/ram_watch.cpp
    ${CMAKE_SOURCE_DIR}/src/debug_control.cpp
    ${CMAKE_SOURCE_DIR}/src/settings.cpp
    ${CMAKE_SOURCE_DIR}/src/motion_player.cpp
    ${CMAKE_SOURCE_DIR}/src/overlay_hooks.cpp
    ${CMAKE_SOURCE_DIR}/src/vru/vru.cpp
    ${CMAKE_SOURCE_DIR}/src/vru/vru_mic.cpp
    ${CMAKE_SOURCE_DIR}/src/vru/asr.cpp
    ${CMAKE_SOURCE_DIR}/rsp/n_aspMain.cpp
)
target_compile_definitions(HeyYouPikachuRecompiled PRIVATE HYP_ROM_XXH3=0x9D29140FAB450973ULL)
target_include_directories(HeyYouPikachuRecompiled PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/lib/N64ModernRuntime/N64Recomp/include
    ${CMAKE_SOURCE_DIR}/lib/rt64/src
    ${CMAKE_SOURCE_DIR}/lib/rt64/src/rhi
    ${CMAKE_SOURCE_DIR}/lib/rt64/src/render
    ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib
    ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/hlslpp/include
    ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/dxc/inc
    ${CMAKE_BINARY_DIR}/rt64/src
)
target_compile_options(HeyYouPikachuRecompiled PRIVATE -fno-strict-aliasing -fms-extensions)
if (CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
    target_compile_options(HeyYouPikachuRecompiled PRIVATE -march=nehalem)
endif()

if (WIN32)
    include(FetchContent)
    set(SDL2_VERSION "2.30.3")
    FetchContent_Declare(
        sdl2
        URL https://github.com/libsdl-org/SDL/releases/download/release-${SDL2_VERSION}/SDL2-devel-${SDL2_VERSION}-VC.zip
    )
    FetchContent_MakeAvailable(sdl2)
    target_include_directories(HeyYouPikachuRecompiled PRIVATE ${sdl2_SOURCE_DIR}/include)
    target_link_directories(HeyYouPikachuRecompiled PRIVATE ${sdl2_SOURCE_DIR}/lib/x64)
    target_link_libraries(HeyYouPikachuRecompiled PRIVATE SDL2 Winmm.lib)

    add_custom_command(TARGET HeyYouPikachuRecompiled POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${sdl2_SOURCE_DIR}/lib/x64/SDL2.dll"
            "${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/dxc/bin/x64/dxil.dll"
            "${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/dxc/bin/x64/dxcompiler.dll"
            $<TARGET_FILE_DIR:HeyYouPikachuRecompiled>)

    # GUI app (no console window). main() attaches/opens a console when HYP_CONSOLE or
    # HYP_TRACE is set; redirected stdout/stderr (test runs) keep working either way.
    set_target_properties(HeyYouPikachuRecompiled PROPERTIES LINK_FLAGS "/SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup")
endif()

target_link_libraries(HeyYouPikachuRecompiled PRIVATE
    RecompiledFuncs
    librecomp
    ultramodern
    rt64
    whisper
)

# VR (OpenXR stereo 3D, docs/vr-plan.txt). Off for the normal builds; Quest builds turn it on.
option(HYP_ENABLE_VR "OpenXR stereo 3D (VR builds)" OFF)
set(OPENXR_SDK_DIR "${CMAKE_SOURCE_DIR}/../tools/openxr-sdk" CACHE PATH "Khronos OpenXR-SDK (headers + loader source)")
set(OPENXR_ANDROID_LOADER "" CACHE FILEPATH "Prebuilt libopenxr_loader.so (arm64) for Quest builds")
if (HYP_ENABLE_VR)
    # The VR panel's font (Roboto, Apache 2.0) embedded as a C array.
    set(VR_FONT_TTF ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/imgui/misc/fonts/Roboto-Medium.ttf)
    if (TARGET file_to_c)
        set(VR_FILE_TO_C file_to_c)                    # built with RT64 (Windows)
    else()
        set(VR_FILE_TO_C ${RT64_HOST_FILE_TO_C})       # Android cross-build: the host tool (RT64's import is folder-local)
    endif()
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/vr/vr_font_roboto.c ${CMAKE_BINARY_DIR}/vr/vr_font_roboto.h
        COMMAND ${VR_FILE_TO_C} ${VR_FONT_TTF} VrFontRoboto ${CMAKE_BINARY_DIR}/vr/vr_font_roboto.c ${CMAKE_BINARY_DIR}/vr/vr_font_roboto.h
        DEPENDS ${VR_FONT_TTF} ${VR_FILE_TO_C})
    target_sources(HeyYouPikachuRecompiled PRIVATE
        ${CMAKE_SOURCE_DIR}/src/vr/hyp_vr.cpp
        ${CMAKE_SOURCE_DIR}/src/vr/vr_ui.cpp
        ${CMAKE_BINARY_DIR}/vr/vr_font_roboto.c)
    target_compile_definitions(HeyYouPikachuRecompiled PRIVATE HYP_VR_ENABLED)
    target_include_directories(HeyYouPikachuRecompiled PRIVATE ${CMAKE_BINARY_DIR}/vr)
    target_include_directories(HeyYouPikachuRecompiled PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${OPENXR_SDK_DIR}/include
        ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/Vulkan-Headers/include
        ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/VulkanMemoryAllocator/include
    )
    if (ANDROID)
        add_library(openxr_loader SHARED IMPORTED)
        set_target_properties(openxr_loader PROPERTIES IMPORTED_LOCATION ${OPENXR_ANDROID_LOADER})
        set(HYP_VR_VERSION "0.4" CACHE STRING "Quest build version (match android/AndroidManifest-vr.xml versionName)")
        target_compile_definitions(HeyYouPikachuRecompiled PRIVATE HYP_VR_BUILD HYP_VERSION_NAME="${HYP_VR_VERSION}")
    else()
        set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
        set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory(${OPENXR_SDK_DIR} ${CMAKE_BINARY_DIR}/openxr EXCLUDE_FROM_ALL)
        if (DYNAMIC_LOADER)
            add_custom_command(TARGET HeyYouPikachuRecompiled POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:openxr_loader> $<TARGET_FILE_DIR:HeyYouPikachuRecompiled>)
        endif()
    endif()
    target_link_libraries(HeyYouPikachuRecompiled PRIVATE openxr_loader)
else()
    target_include_directories(HeyYouPikachuRecompiled PRIVATE ${CMAKE_SOURCE_DIR}/src)
endif()

# Recognizer test tool: asr_test <model.bin> <16-bit wav> "word one" "word two" ...
if (NOT ANDROID)
    add_executable(asr_test ${CMAKE_SOURCE_DIR}/src/vru/asr_test.cpp ${CMAKE_SOURCE_DIR}/src/vru/asr.cpp)
    target_include_directories(asr_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(asr_test PRIVATE whisper)
endif()
