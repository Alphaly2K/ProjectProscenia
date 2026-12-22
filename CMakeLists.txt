cmake_minimum_required(VERSION 3.20)
project(unitas LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(UNITAS_BUILD_TESTS "Build Unitas unit and ABI tests" ON)
option(UNITAS_BUILD_TOOLS "Build Unitas CLI tools" ON)
option(UNITAS_ENABLE_METAL "Build Metal rendering backend on Apple platforms" ON)
option(UNITAS_ENABLE_AVAUDIO "Build AVAudioEngine audio backend on Apple platforms" ON)
option(UNITAS_ENABLE_OPUS "Build optional Ogg Opus decoder when libopus is found" ON)
set(UNITAS_OPUS_DIR "" CACHE PATH "Optional prefix containing include/opus/opus.h and lib/libopus")
set(UNITAS_LEANCLR_DIR "" CACHE PATH "Path to LeanCLR (mono-full) source root")
set(UNITAS_LEANCLR_BUILD_DIR "" CACHE PATH "Path to prebuilt LeanCLR build directory containing libleanclr.a")
option(UNITAS_LEANCLR_GC_DEBUG "Match LeanCLR LEANCLR_GC_DEBUG=ON ABI" ON)
set(UNITAS_HLSLCC_DIR "" CACHE PATH "Path to HLSLcc source root (optional DXBC->MSL tool)")
set(UNITAS_HLSLCC_BUILD_DIR "" CACHE PATH "Path to prebuilt HLSLcc build directory containing libhlslcc.a")
set(UNITAS_STB_DIR "" CACHE PATH "Path to directory containing stb_vorbis.c (optional FSB5 Vorbis smoke)")
set(UNITAS_PURISM_DIR "" CACHE PATH "Path to PurismCore source root (optional MIT Live2D Core v5)")
set(UNITAS_PURISM_BUILD_DIR "" CACHE PATH "Path to prebuilt PurismCore v5 build dir containing libPurismCore-v5.a")
set(UNITAS_BCDEC_DIR "" CACHE PATH "Path to directory containing bcdec.h (optional BC7 decoder)")
set(UNITAS_CRUNCH_DIR "" CACHE PATH "Path to Unity-Technologies/crunch root containing inc/crn_decomp.h (optional Crunch decoder)")

function(unitas_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Pure C11 Script Host ABI boundary.
# ZERO engine headers, ZERO C++ STL, ZERO concrete VM headers allowed here.
# ---------------------------------------------------------------------------
add_library(unitas_script_abi INTERFACE)
target_include_directories(unitas_script_abi INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# Expose a dedicated include path check via C11 compilation test in tests/.

# ---------------------------------------------------------------------------
# Core utilities (math, result, log)
# ---------------------------------------------------------------------------
add_library(unitas_core STATIC
    src/core/log.cpp
    src/core/math.cpp
)
target_include_directories(unitas_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
unitas_apply_warnings(unitas_core)

# ---------------------------------------------------------------------------
# Versioned asset readers and player detector (no VM dependency)
# ---------------------------------------------------------------------------
add_library(unitas_assets STATIC
    src/assets/unity_version.cpp
    src/assets/binary_reader.cpp
    src/assets/serialized_file.cpp
    src/assets/object_decoders.cpp
    src/assets/texture_decoder.cpp
    src/assets/fsb5.cpp
    src/assets/fsb5_vorbis_ogg.cpp
    src/assets/lz4_block.cpp
    src/assets/boot_manifests.cpp
    src/assets/clr_metadata_probe.cpp
    src/assets/shader_probe.cpp
    src/assets/asset_bundle.cpp
    src/assets/asset_database.cpp
    src/assets/player_probe.cpp
)
target_include_directories(unitas_assets PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(unitas_assets PUBLIC unitas_core)
unitas_apply_warnings(unitas_assets)
if(UNITAS_BCDEC_DIR)
    add_library(unitas_tex_bcdec STATIC src/assets/texture_decoder_bcdec.cpp)
    target_include_directories(unitas_tex_bcdec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/assets)
    target_include_directories(unitas_tex_bcdec SYSTEM PRIVATE ${UNITAS_BCDEC_DIR})
    target_compile_definitions(unitas_tex_bcdec PRIVATE UNITAS_HAS_BCDEC=1)
    target_compile_definitions(unitas_assets PRIVATE UNITAS_HAS_BCDEC=1)
    target_link_libraries(unitas_assets PRIVATE unitas_tex_bcdec)
endif()
if(UNITAS_CRUNCH_DIR)
    add_library(unitas_tex_crunch STATIC src/assets/texture_decoder_crunch.cpp)
    target_include_directories(unitas_tex_crunch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/assets)
    if(APPLE)
        target_include_directories(unitas_tex_crunch SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/assets/crunch_apple_shim)
    endif()
    target_include_directories(unitas_tex_crunch SYSTEM PRIVATE ${UNITAS_CRUNCH_DIR}/inc)
    if(NOT MSVC)
        target_compile_options(unitas_tex_crunch PRIVATE -fno-strict-aliasing)
    endif()
    target_compile_definitions(unitas_tex_crunch PRIVATE UNITAS_HAS_CRUNCH=1)
    target_compile_definitions(unitas_assets PRIVATE UNITAS_HAS_CRUNCH=1)
    target_link_libraries(unitas_assets PRIVATE unitas_tex_crunch)
endif()

# ---------------------------------------------------------------------------
# Engine core (depends ONLY on core, assets, and pure C script ABI).
# MUST NEVER link any concrete scripting backend target.
# ---------------------------------------------------------------------------
add_library(unitas_engine STATIC
    src/engine/object_store.cpp
    src/engine/scene_world.cpp
    src/engine/scene_loader.cpp
    src/engine/ui_layout.cpp
    src/engine/icall_registry.cpp
    src/engine/unity_object_bridge.cpp
    src/engine/player_loop.cpp
    src/engine/runtime.cpp
)
target_include_directories(unitas_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(unitas_engine PUBLIC unitas_core unitas_assets unitas_script_abi)
unitas_apply_warnings(unitas_engine)

# ---------------------------------------------------------------------------
# Script backends.
# Each backend MUST link ONLY unitas_script_abi (never unitas_engine).
# ---------------------------------------------------------------------------
add_library(unitas_backend_mock STATIC
    src/script_backends/mock/mock_script_backend.cpp
)
target_include_directories(unitas_backend_mock PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/mock
)
target_link_libraries(unitas_backend_mock PRIVATE unitas_script_abi)
unitas_apply_warnings(unitas_backend_mock)

if(APPLE AND UNITAS_ENABLE_METAL)
    enable_language(OBJCXX)
    add_library(unitas_render_metal STATIC
        src/render/metal/metal_render_backend.mm
    )
    target_include_directories(unitas_render_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(unitas_render_metal PUBLIC unitas_core
        "-framework Metal" "-framework QuartzCore" "-framework CoreGraphics" "-framework Foundation")
    target_compile_options(unitas_render_metal PRIVATE -fobjc-arc)
    unitas_apply_warnings(unitas_render_metal)
endif()

if(APPLE AND UNITAS_ENABLE_AVAUDIO)
    enable_language(OBJCXX)
    add_library(unitas_audio_av STATIC
        src/audio/apple/av_audio_backend.mm
    )
    target_include_directories(unitas_audio_av PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(unitas_audio_av PUBLIC unitas_core
        "-framework AVFoundation" "-framework Foundation")
    target_compile_options(unitas_audio_av PRIVATE -fobjc-arc)
    unitas_apply_warnings(unitas_audio_av)
endif()

if(UNITAS_LEANCLR_DIR AND UNITAS_LEANCLR_BUILD_DIR)
    add_library(unitas_backend_leanclr STATIC
        src/script_backends/leanclr/leanclr_backend.cpp
    )
    target_include_directories(unitas_backend_leanclr PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/leanclr
    )
    target_include_directories(unitas_backend_leanclr SYSTEM PRIVATE
        ${UNITAS_LEANCLR_DIR}/src/runtime
    )
    target_compile_definitions(unitas_backend_leanclr PRIVATE
        LEANCLR_STATIC
        $<$<BOOL:${UNITAS_LEANCLR_GC_DEBUG}>:LEANCLR_GC_DEBUG=1>
    )
    target_link_libraries(unitas_backend_leanclr PRIVATE
        unitas_script_abi
        ${UNITAS_LEANCLR_BUILD_DIR}/libleanclr.a
    )
    if(UNITAS_PURISM_DIR AND UNITAS_PURISM_BUILD_DIR)
        target_sources(unitas_backend_leanclr PRIVATE
            src/script_backends/leanclr/purism_pinvoke_bridge.cpp
        )
        target_include_directories(unitas_backend_leanclr SYSTEM PRIVATE
            ${UNITAS_PURISM_DIR}/include
        )
        target_compile_definitions(unitas_backend_leanclr PRIVATE UNITAS_HAS_PURISM=1)
        target_link_libraries(unitas_backend_leanclr PRIVATE
            ${UNITAS_PURISM_BUILD_DIR}/libPurismCore-v5.a
        )
    endif()
    unitas_apply_warnings(unitas_backend_leanclr)
endif()

if(UNITAS_BUILD_TOOLS)
    add_executable(unitas_probe tools/unitas_probe/main.cpp)
    target_link_libraries(unitas_probe PRIVATE unitas_engine unitas_assets unitas_core)
    unitas_apply_warnings(unitas_probe)

    if(APPLE AND UNITAS_ENABLE_METAL)
        add_executable(unitas_render_smoke tools/unitas_render_smoke/main.cpp)
        target_link_libraries(unitas_render_smoke PRIVATE unitas_render_metal unitas_assets unitas_core)
        unitas_apply_warnings(unitas_render_smoke)

        if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
            add_executable(unitas_window_smoke tools/unitas_window_smoke/main.mm)
            target_link_libraries(unitas_window_smoke PRIVATE
                unitas_render_metal unitas_assets unitas_core
                "-framework AppKit" "-framework QuartzCore" "-framework CoreGraphics" "-framework Foundation")
            target_compile_options(unitas_window_smoke PRIVATE -fobjc-arc)
            unitas_apply_warnings(unitas_window_smoke)
        endif()
    endif()

    if(UNITAS_LEANCLR_DIR AND UNITAS_LEANCLR_BUILD_DIR)
        add_executable(unitas_leanclr_poc tools/unitas_leanclr_poc/main.cpp)
        target_link_libraries(unitas_leanclr_poc PRIVATE unitas_engine unitas_backend_leanclr)
        unitas_apply_warnings(unitas_leanclr_poc)
    endif()

    if(APPLE AND UNITAS_ENABLE_METAL AND UNITAS_HLSLCC_DIR AND UNITAS_HLSLCC_BUILD_DIR)
        add_executable(unitas_shader_smoke tools/unitas_shader_smoke/main.mm)
        target_include_directories(unitas_shader_smoke SYSTEM PRIVATE
            ${UNITAS_HLSLCC_DIR}/include
        )
        target_link_libraries(unitas_shader_smoke PRIVATE
            unitas_assets unitas_core
            ${UNITAS_HLSLCC_BUILD_DIR}/libhlslcc.a
            "-framework Metal" "-framework Foundation"
        )
        target_compile_options(unitas_shader_smoke PRIVATE -fobjc-arc)
        unitas_apply_warnings(unitas_shader_smoke)
    endif()

    if(UNITAS_STB_DIR)
        add_library(unitas_stb_vorbis STATIC ${UNITAS_STB_DIR}/stb_vorbis.c)
        target_compile_definitions(unitas_stb_vorbis PRIVATE STB_VORBIS_NO_STDIO)
        add_executable(unitas_audio_smoke tools/unitas_audio_smoke/main.cpp)
        target_include_directories(unitas_audio_smoke SYSTEM PRIVATE ${UNITAS_STB_DIR})
        target_link_libraries(unitas_audio_smoke PRIVATE unitas_assets unitas_stb_vorbis)
        if(APPLE AND UNITAS_ENABLE_AVAUDIO)
            target_link_libraries(unitas_audio_smoke PRIVATE unitas_audio_av)
            target_compile_definitions(unitas_audio_smoke PRIVATE UNITAS_HAS_AVAUDIO=1)
        endif()
        unitas_apply_warnings(unitas_audio_smoke)
    endif()

    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND UNITAS_ENABLE_METAL
       AND UNITAS_LEANCLR_DIR AND UNITAS_LEANCLR_BUILD_DIR)
        add_executable(unitas_player
            tools/unitas_player/main.mm
            tools/unitas_player/steamworks_dylib_provider.cpp)
        target_link_libraries(unitas_player PRIVATE
            unitas_engine unitas_backend_leanclr unitas_render_metal
            "-framework AppKit" "-framework QuartzCore" "-framework CoreGraphics"
            "-framework CoreText" "-framework Foundation")
        if(UNITAS_ENABLE_AVAUDIO)
            target_link_libraries(unitas_player PRIVATE unitas_audio_av)
            target_compile_definitions(unitas_player PRIVATE UNITAS_HAS_AVAUDIO=1)
        endif()
        if(UNITAS_STB_DIR)
            target_include_directories(unitas_player SYSTEM PRIVATE ${UNITAS_STB_DIR})
            target_link_libraries(unitas_player PRIVATE unitas_stb_vorbis)
            target_compile_definitions(unitas_player PRIVATE UNITAS_HAS_STB_VORBIS=1)
        endif()
        if(UNITAS_ENABLE_OPUS)
            find_path(UNITAS_OPUS_INCLUDE_DIR opus.h
                PATH_SUFFIXES opus
                HINTS "${UNITAS_OPUS_DIR}/include" /opt/homebrew/opt/opus/include /usr/local/opt/opus/include)
            find_library(UNITAS_OPUS_LIBRARY opus
                HINTS "${UNITAS_OPUS_DIR}/lib" /opt/homebrew/opt/opus/lib /usr/local/opt/opus/lib)
            if(UNITAS_OPUS_INCLUDE_DIR AND UNITAS_OPUS_LIBRARY)
                target_sources(unitas_player PRIVATE tools/unitas_player/ogg_opus_decoder.cpp)
                target_include_directories(unitas_player SYSTEM PRIVATE ${UNITAS_OPUS_INCLUDE_DIR})
                target_link_libraries(unitas_player PRIVATE ${UNITAS_OPUS_LIBRARY})
                target_compile_definitions(unitas_player PRIVATE UNITAS_HAS_OPUS=1)
                message(STATUS "Unitas: enabling optional Ogg Opus decoder (${UNITAS_OPUS_LIBRARY})")
            endif()
        endif()
        target_compile_options(unitas_player PRIVATE -fobjc-arc)
        unitas_apply_warnings(unitas_player)
    endif()
endif()

if(UNITAS_BUILD_TESTS)
    enable_testing()

    # Strict pure-C11 compilation test for unitas_script_host.h
    add_executable(test_c_abi_header tests/test_c_abi_header.c)
    target_link_libraries(test_c_abi_header PRIVATE unitas_script_abi)
    unitas_apply_warnings(test_c_abi_header)
    add_test(NAME c_abi_header COMMAND test_c_abi_header)

    add_executable(unitas_tests
        tests/test_main.cpp
        tests/test_assets.cpp
        tests/test_engine.cpp
        tests/test_script_abi.cpp
    )
    target_link_libraries(unitas_tests PRIVATE unitas_engine unitas_backend_mock)
    if(APPLE AND UNITAS_ENABLE_METAL)
        target_link_libraries(unitas_tests PRIVATE unitas_render_metal)
        target_compile_definitions(unitas_tests PRIVATE UNITAS_HAS_METAL=1)
        target_sources(unitas_tests PRIVATE tests/test_metal.cpp)
    endif()
    if(APPLE AND UNITAS_ENABLE_AVAUDIO)
        target_link_libraries(unitas_tests PRIVATE unitas_audio_av)
        target_compile_definitions(unitas_tests PRIVATE UNITAS_HAS_AVAUDIO=1)
        target_sources(unitas_tests PRIVATE tests/test_audio.cpp)
    endif()
    unitas_apply_warnings(unitas_tests)
    add_test(NAME unitas_tests COMMAND unitas_tests)
endif()
