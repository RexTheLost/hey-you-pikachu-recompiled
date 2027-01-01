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
    vru_voice
)

# Pin and verify the host header, target runtime and offline keyword model.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(voice_dir "${CMAKE_BINARY_DIR}/voice")
set(model_dir "${CMAKE_BINARY_DIR}/data/models/zipformer")
if (ANDROID)
    set(voice_platform android)
    set(voice_link "${voice_dir}/lib/libsherpa-onnx-c-api.so")
    set(voice_runtime "${voice_dir}/lib/libonnxruntime.so")
else()
    set(voice_platform windows)
    set(voice_link "${voice_dir}/lib/sherpa-onnx-c-api.lib")
    set(voice_runtime "${CMAKE_BINARY_DIR}/sherpa-onnx-c-api.dll" "${CMAKE_BINARY_DIR}/onnxruntime.dll")
endif()
set(voice_files ${voice_link} ${voice_runtime} "${voice_dir}/include/sherpa-onnx/c-api/c-api.h")
foreach(file encoder.onnx decoder.onnx joiner.onnx tokens.txt empty.txt english.phone
             custom.phone variants.phone fallback.phone filtered.phone)
    list(APPEND voice_files "${model_dir}/${file}")
endforeach()
file(GLOB voice_profiles CONFIGURE_DEPENDS src/vru/zipformer/english/*.phone)
add_custom_command(OUTPUT ${voice_files}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/prepare_voice.py"
            ${voice_platform} "${CMAKE_BINARY_DIR}"
    DEPENDS tools/prepare_voice.py ${voice_profiles}
    VERBATIM)
add_custom_target(voice_assets DEPENDS ${voice_files})

add_library(vru_voice STATIC src/vru/asr.cpp src/vru/wav.cpp
    src/vru/zipformer/us_phones.cpp src/vru/zipformer/vru_kws.cpp
    src/vru/zipformer/speech_adaptation.cpp)
add_dependencies(vru_voice voice_assets)
target_include_directories(vru_voice PUBLIC src/vru/zipformer PRIVATE include "${voice_dir}/include")
target_link_libraries(vru_voice PRIVATE "${voice_link}")
set_target_properties(vru_voice PROPERTIES POSITION_INDEPENDENT_CODE ON)

if (NOT ANDROID)
    add_executable(asr_test src/vru/asr_test.cpp)
    target_include_directories(asr_test PRIVATE include)
    target_link_libraries(asr_test PRIVATE vru_voice)

    enable_testing()
    add_executable(test_speech_endpoint tools/test_speech_endpoint.cpp)
    add_test(NAME speech_endpoint COMMAND test_speech_endpoint)
    add_executable(test_records src/vru/zipformer/test_records.cpp)
    target_link_libraries(test_records PRIVATE vru_voice)
    add_test(NAME vru_records COMMAND test_records)
    add_executable(test_adaptation src/vru/zipformer/test_adaptation.cpp)
    target_link_libraries(test_adaptation PRIVATE vru_voice)
    add_test(NAME speech_adaptation COMMAND test_adaptation)
endif()
