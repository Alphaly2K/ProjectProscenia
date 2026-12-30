cmake_minimum_required(VERSION 3.20)
project(proscenia LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PROSCENIA_BUILD_TESTS "Build Proscenia unit and ABI tests" ON)
option(PROSCENIA_BUILD_TOOLS "Build Proscenia CLI tools" ON)
option(PROSCENIA_ENABLE_GLES "Build EGL/OpenGL ES 3.0 rendering backend on Android" ON)
option(PROSCENIA_ENABLE_AAUDIO "Build AAudio audio backend on Android (API 26+)" ON)
option(PROSCENIA_ENABLE_OPUS "Build optional Ogg Opus decoder when libopus is found" ON)
option(PROSCENIA_ENABLE_WEBP "Build optional WebP decoder when libwebpdecoder/libwebp is found" ON)
option(PROSCENIA_ENABLE_FFMPEG "Build optional FFmpeg cross-platform video decoder when FFmpeg is found" ON)
option(PROSCENIA_ENABLE_FREETYPE "Build cross-platform FreeType text rasterizer when freetype2 is found" ON)
option(PROSCENIA_ENABLE_HARFBUZZ "Use HarfBuzz shaping with FreeType text rasterizer when harfbuzz is found" ON)
option(PROSCENIA_ENABLE_SDL3 "Build optional SDL3 audio backend and unified SDL3 player when SDL3 is found" ON)
option(PROSCENIA_ENABLE_TYRANOR_COMPAT "Build Tyranor-Next runtime module compatibility layer" ON)
set(PROSCENIA_OPUS_DIR "" CACHE PATH "Optional prefix containing include/opus/opus.h and lib/libopus")
set(PROSCENIA_WEBP_DIR "" CACHE PATH "Optional prefix containing include/webp/decode.h and lib/libwebpdecoder")
set(PROSCENIA_FFMPEG_DIR "" CACHE PATH "Optional prefix containing FFmpeg include/libavformat/avformat.h and lib/")
set(PROSCENIA_FREETYPE_DIR "" CACHE PATH "Optional prefix containing include/freetype2/ft2build.h and lib/libfreetype")
set(PROSCENIA_HARFBUZZ_DIR "" CACHE PATH "Optional prefix containing include/harfbuzz/hb.h and lib/libharfbuzz")
set(PROSCENIA_LEANCLR_DIR "" CACHE PATH "Path to LeanCLR (mono-full) source root")
set(PROSCENIA_LEANCLR_BUILD_DIR "" CACHE PATH "Path to prebuilt LeanCLR build directory containing libleanclr.a")
option(PROSCENIA_LEANCLR_GC_DEBUG "Match LeanCLR LEANCLR_GC_DEBUG=ON ABI (OFF avoids quarantine leak)" OFF)
set(PROSCENIA_HLSLCC_DIR "" CACHE PATH "Path to HLSLcc source root (optional DXBC->MSL tool)")
set(PROSCENIA_HLSLCC_BUILD_DIR "" CACHE PATH "Path to prebuilt HLSLcc build directory containing libhlslcc.a")
set(PROSCENIA_STB_DIR "" CACHE PATH "Path to directory containing stb_vorbis.c (optional FSB5 Vorbis smoke)")
set(PROSCENIA_PURISM_DIR "" CACHE PATH "Path to PurismCore source root (optional MIT Live2D Core v5)")
set(PROSCENIA_PURISM_BUILD_DIR "" CACHE PATH "Path to prebuilt PurismCore v5 build dir containing libPurismCore-v5.a")
set(PROSCENIA_BCDEC_DIR "" CACHE PATH "Path to directory containing bcdec.h (optional BC7 decoder)")
set(PROSCENIA_CRUNCH_DIR "" CACHE PATH "Path to Unity-Technologies/crunch root containing inc/crn_decomp.h (optional Crunch decoder)")

function(proscenia_apply_warnings target)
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
add_library(proscenia_script_abi INTERFACE)
target_include_directories(proscenia_script_abi INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# Expose a dedicated include path check via C11 compilation test in tests/.

# ---------------------------------------------------------------------------
# Core utilities (math, result, log)
# ---------------------------------------------------------------------------
add_library(proscenia_core STATIC
    src/core/log.cpp
    src/core/math.cpp
    src/core/memory.cpp
)
target_include_directories(proscenia_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
proscenia_apply_warnings(proscenia_core)

# ---------------------------------------------------------------------------
# Versioned asset readers and player detector (no VM dependency)
# ---------------------------------------------------------------------------
add_library(proscenia_assets STATIC
    src/assets/unity_version.cpp
    src/assets/binary_reader.cpp
    src/assets/serialized_file.cpp
    src/assets/object_decoders.cpp
    src/assets/texture_decoder.cpp
    src/assets/fsb5.cpp
    src/assets/fsb5_vorbis_headers.cpp
    src/assets/fsb5_vorbis_ogg.cpp
    src/assets/lz4_block.cpp
    src/assets/lzma_block.cpp
    src/assets/boot_manifests.cpp
    src/assets/clr_metadata_probe.cpp
    src/assets/shader_probe.cpp
    src/assets/asset_bundle.cpp
    src/assets/asset_database.cpp
    src/assets/player_probe.cpp
)
target_include_directories(proscenia_assets PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(proscenia_assets PUBLIC proscenia_core)
proscenia_apply_warnings(proscenia_assets)
if(PROSCENIA_BCDEC_DIR)
    add_library(proscenia_tex_bcdec STATIC src/assets/texture_decoder_bcdec.cpp)
    target_include_directories(proscenia_tex_bcdec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/assets)
    target_include_directories(proscenia_tex_bcdec SYSTEM PRIVATE ${PROSCENIA_BCDEC_DIR})
    target_compile_definitions(proscenia_tex_bcdec PRIVATE PROSCENIA_HAS_BCDEC=1)
    target_compile_definitions(proscenia_assets PRIVATE PROSCENIA_HAS_BCDEC=1)
    target_link_libraries(proscenia_assets PRIVATE proscenia_tex_bcdec)
endif()
if(PROSCENIA_CRUNCH_DIR)
    add_library(proscenia_tex_crunch STATIC src/assets/texture_decoder_crunch.cpp)
    target_include_directories(proscenia_tex_crunch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/assets)
    if(APPLE)
        target_include_directories(proscenia_tex_crunch SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/assets/crunch_apple_shim)
    endif()
    target_include_directories(proscenia_tex_crunch SYSTEM PRIVATE ${PROSCENIA_CRUNCH_DIR}/inc)
    if(NOT MSVC)
        target_compile_options(proscenia_tex_crunch PRIVATE -fno-strict-aliasing)
    endif()
    target_compile_definitions(proscenia_tex_crunch PRIVATE PROSCENIA_HAS_CRUNCH=1)
    target_compile_definitions(proscenia_assets PRIVATE PROSCENIA_HAS_CRUNCH=1)
    target_link_libraries(proscenia_assets PRIVATE proscenia_tex_crunch)
endif()

# ---------------------------------------------------------------------------
# Engine core (depends ONLY on core, assets, and pure C script ABI).
# MUST NEVER link any concrete scripting backend target.
# ---------------------------------------------------------------------------
add_library(proscenia_engine STATIC
    src/engine/object_store.cpp
    src/engine/scene_world.cpp
    src/engine/scene_loader.cpp
    src/engine/ui_layout.cpp
    src/engine/ui_scene_utils.cpp
    src/engine/tmp_sdf_font.cpp
    src/engine/image_encode_stb.cpp
    src/engine/player_frame_renderer.cpp
    src/engine/icall_registry.cpp
    src/engine/unity_object_bridge.cpp
    src/engine/bridge/bridge_helpers.cpp
    src/engine/bridge/bridge_runtime.cpp
    src/engine/bridge/bridge_materialize.cpp
    src/engine/bridge/bridge_icalls_core.cpp
    src/engine/bridge/bridge_icalls_graphics.cpp
    src/engine/bridge/bridge_icalls_ui.cpp
    src/engine/bridge/bridge_icalls_media.cpp
    src/engine/bridge/bridge_icalls_assets.cpp
    src/engine/bridge/bridge_icalls_2d_core.cpp
    src/engine/bridge/bridge_icalls_2d_vfx.cpp
    src/engine/player_loop.cpp
    src/engine/runtime.cpp
)
target_include_directories(proscenia_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(proscenia_engine SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
target_link_libraries(proscenia_engine PUBLIC proscenia_core proscenia_assets proscenia_script_abi)
if(PROSCENIA_ENABLE_WEBP)
    find_path(PROSCENIA_WEBP_INCLUDE_DIR webp/decode.h
        HINTS "${PROSCENIA_WEBP_DIR}/include" /opt/homebrew/opt/webp/include /usr/local/opt/webp/include)
    find_library(PROSCENIA_WEBP_LIBRARY NAMES webpdecoder webp
        HINTS "${PROSCENIA_WEBP_DIR}/lib" /opt/homebrew/opt/webp/lib /usr/local/opt/webp/lib)
    if(PROSCENIA_WEBP_INCLUDE_DIR AND PROSCENIA_WEBP_LIBRARY)
        target_include_directories(proscenia_engine SYSTEM PRIVATE ${PROSCENIA_WEBP_INCLUDE_DIR})
        target_link_libraries(proscenia_engine PRIVATE ${PROSCENIA_WEBP_LIBRARY})
        target_compile_definitions(proscenia_engine PUBLIC PROSCENIA_HAS_WEBP=1)
        message(STATUS "Proscenia: enabling optional WebP decoder (${PROSCENIA_WEBP_LIBRARY})")
    endif()
endif()
set(PROSCENIA_USING_FREETYPE OFF)
if(PROSCENIA_ENABLE_FREETYPE)
    find_path(PROSCENIA_FREETYPE_INCLUDE_DIR ft2build.h
        PATH_SUFFIXES freetype2
        HINTS "${PROSCENIA_FREETYPE_DIR}/include" /opt/homebrew/opt/freetype/include /usr/local/opt/freetype/include /usr/include)
    find_library(PROSCENIA_FREETYPE_LIBRARY NAMES freetype
        HINTS "${PROSCENIA_FREETYPE_DIR}/lib" /opt/homebrew/opt/freetype/lib /usr/local/opt/freetype/lib)
    if(PROSCENIA_FREETYPE_INCLUDE_DIR AND PROSCENIA_FREETYPE_LIBRARY)
        set(PROSCENIA_USING_FREETYPE ON)
        target_sources(proscenia_engine PRIVATE src/engine/freetype_text_rasterizer.cpp)
        target_include_directories(proscenia_engine SYSTEM PRIVATE ${PROSCENIA_FREETYPE_INCLUDE_DIR})
        target_link_libraries(proscenia_engine PRIVATE ${PROSCENIA_FREETYPE_LIBRARY})
        target_compile_definitions(proscenia_engine PUBLIC PROSCENIA_HAS_FREETYPE=1)
        message(STATUS "Proscenia: enabling cross-platform FreeType text rasterizer (${PROSCENIA_FREETYPE_LIBRARY})")
        if(PROSCENIA_ENABLE_HARFBUZZ)
            find_path(PROSCENIA_HARFBUZZ_INCLUDE_DIR hb.h
                PATH_SUFFIXES harfbuzz
                HINTS "${PROSCENIA_HARFBUZZ_DIR}/include" /opt/homebrew/opt/harfbuzz/include /usr/local/opt/harfbuzz/include /usr/include)
            find_library(PROSCENIA_HARFBUZZ_LIBRARY NAMES harfbuzz
                HINTS "${PROSCENIA_HARFBUZZ_DIR}/lib" /opt/homebrew/opt/harfbuzz/lib /usr/local/opt/harfbuzz/lib)
            if(PROSCENIA_HARFBUZZ_INCLUDE_DIR AND PROSCENIA_HARFBUZZ_LIBRARY)
                target_include_directories(proscenia_engine SYSTEM PRIVATE ${PROSCENIA_HARFBUZZ_INCLUDE_DIR})
                target_link_libraries(proscenia_engine PRIVATE ${PROSCENIA_HARFBUZZ_LIBRARY})
                target_compile_definitions(proscenia_engine PRIVATE PROSCENIA_HAS_HARFBUZZ=1)
                message(STATUS "Proscenia: enabling HarfBuzz shaping (${PROSCENIA_HARFBUZZ_LIBRARY})")
            endif()
        endif()
    else()
        message(STATUS "Proscenia: FreeType not found; skipping cross-platform FreeType text rasterizer")
    endif()
endif()
set(PROSCENIA_USING_FFMPEG OFF)
if(PROSCENIA_ENABLE_FFMPEG)
    set(_PROSCENIA_FFMPEG_INC_HINTS "${PROSCENIA_FFMPEG_DIR}/include")
    set(_PROSCENIA_FFMPEG_LIB_HINTS "${PROSCENIA_FFMPEG_DIR}/lib")
    if(NOT ANDROID AND NOT IOS)
        list(APPEND _PROSCENIA_FFMPEG_INC_HINTS
            /opt/homebrew/opt/ffmpeg/include
            /opt/homebrew/include
            /usr/local/opt/ffmpeg/include
            /usr/local/include
            /usr/include)
        list(APPEND _PROSCENIA_FFMPEG_LIB_HINTS
            /opt/homebrew/opt/ffmpeg/lib
            /opt/homebrew/lib
            /usr/local/opt/ffmpeg/lib
            /usr/local/lib)
    endif()
    find_path(PROSCENIA_FFMPEG_INCLUDE_DIR libavformat/avformat.h
        HINTS ${_PROSCENIA_FFMPEG_INC_HINTS}
        NO_DEFAULT_PATH)
    if(NOT PROSCENIA_FFMPEG_INCLUDE_DIR AND NOT ANDROID AND NOT IOS)
        find_path(PROSCENIA_FFMPEG_INCLUDE_DIR libavformat/avformat.h)
    endif()
    find_library(PROSCENIA_FFMPEG_AVFORMAT NAMES avformat HINTS ${_PROSCENIA_FFMPEG_LIB_HINTS})
    find_library(PROSCENIA_FFMPEG_AVCODEC NAMES avcodec HINTS ${_PROSCENIA_FFMPEG_LIB_HINTS})
    find_library(PROSCENIA_FFMPEG_AVUTIL NAMES avutil HINTS ${_PROSCENIA_FFMPEG_LIB_HINTS})
    find_library(PROSCENIA_FFMPEG_SWSCALE NAMES swscale HINTS ${_PROSCENIA_FFMPEG_LIB_HINTS})
    find_library(PROSCENIA_FFMPEG_SWRESAMPLE NAMES swresample HINTS ${_PROSCENIA_FFMPEG_LIB_HINTS})
    if(PROSCENIA_FFMPEG_INCLUDE_DIR AND PROSCENIA_FFMPEG_AVFORMAT AND PROSCENIA_FFMPEG_AVCODEC
       AND PROSCENIA_FFMPEG_AVUTIL AND PROSCENIA_FFMPEG_SWSCALE AND PROSCENIA_FFMPEG_SWRESAMPLE)
        set(PROSCENIA_USING_FFMPEG ON)
        target_sources(proscenia_engine PRIVATE src/video/video_decoder_ffmpeg.cpp)
        target_include_directories(proscenia_engine SYSTEM PRIVATE ${PROSCENIA_FFMPEG_INCLUDE_DIR})
        target_link_libraries(proscenia_engine PRIVATE
            ${PROSCENIA_FFMPEG_AVFORMAT}
            ${PROSCENIA_FFMPEG_AVCODEC}
            ${PROSCENIA_FFMPEG_AVUTIL}
            ${PROSCENIA_FFMPEG_SWSCALE}
            ${PROSCENIA_FFMPEG_SWRESAMPLE})
        target_compile_definitions(proscenia_engine PUBLIC PROSCENIA_HAS_FFMPEG=1)
        message(STATUS "Proscenia: enabling optional FFmpeg video decoder (${PROSCENIA_FFMPEG_AVFORMAT})")
    endif()
endif()
if(NOT PROSCENIA_USING_FFMPEG)
    target_sources(proscenia_engine PRIVATE src/video/video_decoder_stub.cpp)
    message(STATUS "Proscenia: FFmpeg not found or disabled; using VideoDecoder null stub")
endif()
if(ANDROID AND PROSCENIA_ENABLE_GLES)
    target_compile_definitions(proscenia_engine PRIVATE PROSCENIA_HAS_GLES=1)
endif()
proscenia_apply_warnings(proscenia_engine)

# ---------------------------------------------------------------------------
# Optional Tyranor-Next third-party runtime module compatibility layer.
# Sits strictly above proscenia_engine (never linked into core/engine or backends).
# ---------------------------------------------------------------------------
set(PROSCENIA_ANDROID_API 0)
if(ANDROID)
    if(DEFINED ANDROID_PLATFORM_LEVEL AND ANDROID_PLATFORM_LEVEL GREATER 0)
        set(PROSCENIA_ANDROID_API "${ANDROID_PLATFORM_LEVEL}")
    elseif(DEFINED CMAKE_ANDROID_API AND CMAKE_ANDROID_API GREATER 0)
        set(PROSCENIA_ANDROID_API "${CMAKE_ANDROID_API}")
    elseif(CMAKE_SYSTEM_VERSION GREATER 1)
        set(PROSCENIA_ANDROID_API "${CMAKE_SYSTEM_VERSION}")
    endif()
endif()
if(PROSCENIA_ENABLE_TYRANOR_COMPAT)
    add_library(proscenia_tyranor_compat STATIC
        src/compat/tyranor/tyranor_adapter.cpp
    )
    target_include_directories(proscenia_tyranor_compat PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(proscenia_tyranor_compat PUBLIC proscenia_engine)
    proscenia_apply_warnings(proscenia_tyranor_compat)

    if(ANDROID)
        add_library(proscenia_tyranor_jni SHARED
            src/compat/tyranor/tyranor_jni.cpp
        )
        target_link_libraries(proscenia_tyranor_jni PRIVATE proscenia_tyranor_compat android log)
        if(PROSCENIA_ENABLE_GLES)
            target_link_libraries(proscenia_tyranor_jni PRIVATE proscenia_render_gles)
            target_compile_definitions(proscenia_tyranor_jni PRIVATE PROSCENIA_HAS_GLES=1)
        endif()
        if(PROSCENIA_ENABLE_AAUDIO AND PROSCENIA_ANDROID_API GREATER_EQUAL 26)
            target_link_libraries(proscenia_tyranor_jni PRIVATE proscenia_audio_aaudio)
            target_compile_definitions(proscenia_tyranor_jni PRIVATE PROSCENIA_HAS_AAUDIO=1)
        endif()
        if(PROSCENIA_LEANCLR_DIR AND PROSCENIA_LEANCLR_BUILD_DIR)
            target_link_libraries(proscenia_tyranor_jni PRIVATE proscenia_backend_leanclr)
            target_compile_definitions(proscenia_tyranor_jni PRIVATE PROSCENIA_HAS_LEANCLR=1)
        endif()
        if(PROSCENIA_STB_DIR)
            target_include_directories(proscenia_tyranor_jni SYSTEM PRIVATE ${PROSCENIA_STB_DIR})
            target_link_libraries(proscenia_tyranor_jni PRIVATE proscenia_stb_vorbis)
            target_compile_definitions(proscenia_tyranor_jni PRIVATE PROSCENIA_HAS_STB_VORBIS=1)
        endif()
        proscenia_apply_warnings(proscenia_tyranor_jni)
    endif()
endif()

# ---------------------------------------------------------------------------
# Script backends.
# Each backend MUST link ONLY proscenia_script_abi (never proscenia_engine).
# ---------------------------------------------------------------------------
add_library(proscenia_backend_mock STATIC
    src/script_backends/mock/mock_script_backend.cpp
)
target_include_directories(proscenia_backend_mock PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/mock
)
target_link_libraries(proscenia_backend_mock PRIVATE proscenia_script_abi)
proscenia_apply_warnings(proscenia_backend_mock)

if(NOT WIN32)
    add_library(proscenia_backend_il2cpp STATIC
        src/script_backends/il2cpp/il2cpp_backend.cpp
    )
    target_include_directories(proscenia_backend_il2cpp PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/il2cpp
    )
    target_link_libraries(proscenia_backend_il2cpp PRIVATE proscenia_script_abi ${CMAKE_DL_LIBS})
    proscenia_apply_warnings(proscenia_backend_il2cpp)

    add_library(proscenia_backend_il2cpp_wire STATIC
        src/script_backends/il2cpp_wire/il2cpp_wire_backend.cpp
    )
    target_include_directories(proscenia_backend_il2cpp_wire PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/il2cpp_wire
    )
    target_link_libraries(proscenia_backend_il2cpp_wire PRIVATE proscenia_script_abi ${CMAKE_DL_LIBS})
    proscenia_apply_warnings(proscenia_backend_il2cpp_wire)

    add_library(proscenia_backend_mono STATIC
        src/script_backends/mono/mono_backend.cpp
    )
    target_include_directories(proscenia_backend_mono PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/mono
    )
    target_link_libraries(proscenia_backend_mono PRIVATE proscenia_script_abi ${CMAKE_DL_LIBS})
    if(NOT IOS AND NOT EMSCRIPTEN AND NOT ANDROID)
        find_path(PROSCENIA_FFI_INCLUDE_DIR ffi.h
            HINTS /opt/homebrew/opt/libffi/include /usr/local/opt/libffi/include)
        find_library(PROSCENIA_FFI_LIBRARY ffi
            HINTS /opt/homebrew/opt/libffi/lib /usr/local/opt/libffi/lib)
        if(PROSCENIA_FFI_INCLUDE_DIR AND PROSCENIA_FFI_LIBRARY)
            target_include_directories(proscenia_backend_mono SYSTEM PRIVATE
                ${PROSCENIA_FFI_INCLUDE_DIR})
            target_link_libraries(proscenia_backend_mono PRIVATE ${PROSCENIA_FFI_LIBRARY})
            target_compile_definitions(proscenia_backend_mono PRIVATE PROSCENIA_HAS_LIBFFI=1)
            message(STATUS "Proscenia: enabling libffi icall bridge for mono backend (${PROSCENIA_FFI_LIBRARY})")
        endif()
    endif()
    proscenia_apply_warnings(proscenia_backend_mono)
endif()

if(ANDROID AND PROSCENIA_ENABLE_GLES)
    add_library(proscenia_render_gles STATIC
        src/render/gles/gles_render_backend.cpp
    )
    target_include_directories(proscenia_render_gles PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(proscenia_render_gles PUBLIC proscenia_core EGL GLESv3 android)
    proscenia_apply_warnings(proscenia_render_gles)
endif()

if(ANDROID AND PROSCENIA_ENABLE_AAUDIO)
    if(PROSCENIA_ANDROID_API GREATER_EQUAL 26)
        add_library(proscenia_audio_aaudio STATIC
            src/audio/android/aaudio_backend.cpp
        )
        target_include_directories(proscenia_audio_aaudio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(proscenia_audio_aaudio PUBLIC proscenia_core aaudio)
        proscenia_apply_warnings(proscenia_audio_aaudio)
    else()
        message(STATUS "Proscenia: skipping AAudio backend (Android API=${PROSCENIA_ANDROID_API} < 26)")
    endif()
endif()

if(PROSCENIA_LEANCLR_DIR AND PROSCENIA_LEANCLR_BUILD_DIR)
    add_library(proscenia_backend_leanclr STATIC
        src/script_backends/leanclr/leanclr_backend.cpp
        src/script_backends/leanclr/game_quirks_pinvoke.cpp
        src/script_backends/leanclr/gdiplus_shim.cpp
        src/script_backends/leanclr/wire_dllhost_provider.cpp
    )
    target_include_directories(proscenia_backend_leanclr PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/leanclr
    )
    target_include_directories(proscenia_backend_leanclr SYSTEM PRIVATE
        ${PROSCENIA_LEANCLR_DIR}/src/runtime
    )
    target_compile_definitions(proscenia_backend_leanclr PRIVATE
        LEANCLR_STATIC
        $<$<BOOL:${PROSCENIA_LEANCLR_GC_DEBUG}>:LEANCLR_GC_DEBUG=1>
    )
    target_link_libraries(proscenia_backend_leanclr PRIVATE
        proscenia_script_abi
        ${PROSCENIA_LEANCLR_BUILD_DIR}/libleanclr.a
    )
    if(PROSCENIA_PURISM_DIR AND PROSCENIA_PURISM_BUILD_DIR)
        target_sources(proscenia_backend_leanclr PRIVATE
            src/script_backends/leanclr/purism_pinvoke_bridge.cpp
        )
        target_include_directories(proscenia_backend_leanclr SYSTEM PRIVATE
            ${PROSCENIA_PURISM_DIR}/include
        )
        target_compile_definitions(proscenia_backend_leanclr PRIVATE PROSCENIA_HAS_PURISM=1)
        target_link_libraries(proscenia_backend_leanclr PRIVATE
            ${PROSCENIA_PURISM_BUILD_DIR}/libPurismCore-v5.a
        )
    endif()
    proscenia_apply_warnings(proscenia_backend_leanclr)
endif()

if(PROSCENIA_ENABLE_SDL3 AND NOT ANDROID)
    find_package(SDL3 CONFIG QUIET)
    if(SDL3_FOUND)
        add_library(proscenia_audio_sdl STATIC
            src/audio/sdl/sdl_audio_backend.cpp
        )
        target_include_directories(proscenia_audio_sdl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(proscenia_audio_sdl PUBLIC proscenia_core PRIVATE SDL3::SDL3)
        proscenia_apply_warnings(proscenia_audio_sdl)
        message(STATUS "Proscenia: enabling optional SDL3 audio backend (${SDL3_VERSION})")

        add_library(proscenia_render_sdl_gpu STATIC
            src/render/sdl_gpu/sdl_gpu_render_backend.cpp
        )
        target_include_directories(proscenia_render_sdl_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(proscenia_render_sdl_gpu PUBLIC proscenia_core PRIVATE SDL3::SDL3)
        proscenia_apply_warnings(proscenia_render_sdl_gpu)
    else()
        message(STATUS "Proscenia: SDL3 not found; skipping optional SDL3 targets")
    endif()
endif()

if(PROSCENIA_STB_DIR)
    add_library(proscenia_stb_vorbis STATIC ${PROSCENIA_STB_DIR}/stb_vorbis.c)
    target_compile_definitions(proscenia_stb_vorbis PRIVATE STB_VORBIS_NO_STDIO)
endif()

if(PROSCENIA_BUILD_TOOLS)
    add_executable(proscenia_probe tools/proscenia_probe/main.cpp)
    target_link_libraries(proscenia_probe PRIVATE proscenia_engine proscenia_assets proscenia_core)
    proscenia_apply_warnings(proscenia_probe)

    if(PROSCENIA_LEANCLR_DIR AND PROSCENIA_LEANCLR_BUILD_DIR)
        add_executable(proscenia_leanclr_poc tools/proscenia_leanclr_poc/main.cpp)
        target_link_libraries(proscenia_leanclr_poc PRIVATE proscenia_engine proscenia_backend_leanclr)
        if(NOT IOS AND NOT EMSCRIPTEN AND NOT WIN32)
            set_target_properties(proscenia_leanclr_poc PROPERTIES ENABLE_EXPORTS ON)
        endif()
        proscenia_apply_warnings(proscenia_leanclr_poc)
    endif()

    if(PROSCENIA_STB_DIR)
        add_executable(proscenia_audio_smoke tools/proscenia_audio_smoke/main.cpp)
        target_include_directories(proscenia_audio_smoke SYSTEM PRIVATE ${PROSCENIA_STB_DIR})
        target_link_libraries(proscenia_audio_smoke PRIVATE proscenia_assets proscenia_stb_vorbis)
        if(TARGET proscenia_audio_sdl)
            target_link_libraries(proscenia_audio_smoke PRIVATE proscenia_audio_sdl)
            target_compile_definitions(proscenia_audio_smoke PRIVATE PROSCENIA_HAS_SDL_AUDIO=1)
        endif()
        proscenia_apply_warnings(proscenia_audio_smoke)
    endif()

    if(TARGET proscenia_audio_sdl AND PROSCENIA_LEANCLR_DIR AND PROSCENIA_LEANCLR_BUILD_DIR)
        add_executable(proscenia_player
            tools/proscenia_player/main.cpp
            tools/proscenia_player/steamworks_dylib_provider.cpp)
        set_target_properties(proscenia_player PROPERTIES ENABLE_EXPORTS ON)
        target_include_directories(proscenia_player PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/proscenia_player)
        target_link_libraries(proscenia_player PRIVATE
            proscenia_engine proscenia_backend_leanclr proscenia_audio_sdl
            proscenia_render_sdl_gpu SDL3::SDL3)
        if(NOT IOS AND NOT EMSCRIPTEN AND NOT WIN32)
            set_target_properties(proscenia_player PROPERTIES ENABLE_EXPORTS ON)
            if(APPLE)
                target_link_options(proscenia_player PRIVATE
                    "-Wl,-force_load,${PROSCENIA_LEANCLR_BUILD_DIR}/libleanclr.a")
            else()
                target_link_options(proscenia_player PRIVATE
                    "-Wl,--whole-archive" "${PROSCENIA_LEANCLR_BUILD_DIR}/libleanclr.a"
                    "-Wl,--no-whole-archive")
            endif()
        endif()
        if(TARGET proscenia_backend_il2cpp)
            target_link_libraries(proscenia_player PRIVATE proscenia_backend_il2cpp)
            target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_IL2CPP=1)
        endif()
        if(TARGET proscenia_backend_il2cpp_wire)
            target_link_libraries(proscenia_player PRIVATE proscenia_backend_il2cpp_wire)
            target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_IL2CPP_WIRE=1)
        endif()
        if(TARGET proscenia_backend_mono)
            target_link_libraries(proscenia_player PRIVATE proscenia_backend_mono)
            target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_MONO=1)
        endif()
        target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_SDL_GPU=1)
        if(PROSCENIA_STB_DIR)
            target_include_directories(proscenia_player SYSTEM PRIVATE ${PROSCENIA_STB_DIR})
            target_link_libraries(proscenia_player PRIVATE proscenia_stb_vorbis)
            target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_STB_VORBIS=1)
        endif()
        if(PROSCENIA_ENABLE_OPUS)
            find_path(PROSCENIA_OPUS_INCLUDE_DIR opus.h
                PATH_SUFFIXES opus
                HINTS "${PROSCENIA_OPUS_DIR}/include" /opt/homebrew/opt/opus/include /usr/local/opt/opus/include)
            find_library(PROSCENIA_OPUS_LIBRARY opus
                HINTS "${PROSCENIA_OPUS_DIR}/lib" /opt/homebrew/opt/opus/lib /usr/local/opt/opus/lib)
            if(PROSCENIA_OPUS_INCLUDE_DIR AND PROSCENIA_OPUS_LIBRARY)
                target_sources(proscenia_player PRIVATE tools/proscenia_player/ogg_opus_decoder.cpp)
                target_include_directories(proscenia_player SYSTEM PRIVATE ${PROSCENIA_OPUS_INCLUDE_DIR})
                target_link_libraries(proscenia_player PRIVATE ${PROSCENIA_OPUS_LIBRARY})
                target_compile_definitions(proscenia_player PRIVATE PROSCENIA_HAS_OPUS=1)
                message(STATUS "Proscenia: enabling optional Ogg Opus decoder (${PROSCENIA_OPUS_LIBRARY})")
            endif()
        endif()
        proscenia_apply_warnings(proscenia_player)
    endif()
endif()

if(PROSCENIA_BUILD_TESTS)
    enable_testing()

    # Strict pure-C11 compilation test for proscenia_script_host.h
    add_executable(test_c_abi_header tests/test_c_abi_header.c)
    target_link_libraries(test_c_abi_header PRIVATE proscenia_script_abi)
    proscenia_apply_warnings(test_c_abi_header)
    add_test(NAME c_abi_header COMMAND test_c_abi_header)

    add_executable(proscenia_tests
        tests/test_main.cpp
        tests/test_assets.cpp
        tests/test_engine.cpp
        tests/test_script_abi.cpp
    )
    target_link_libraries(proscenia_tests PRIVATE proscenia_backend_mock)
    if(PROSCENIA_ENABLE_TYRANOR_COMPAT)
        target_link_libraries(proscenia_tests PRIVATE proscenia_tyranor_compat)
        target_compile_definitions(proscenia_tests PRIVATE
            PROSCENIA_HAS_TYRANOR_COMPAT=1
            PROSCENIA_TYRANOR_MANIFEST_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tools/proscenia_tyranor_module/src/main/res/raw/tyranor_runtime.json"
        )
        target_sources(proscenia_tests PRIVATE tests/test_tyranor_compat.cpp)
    else()
        target_link_libraries(proscenia_tests PRIVATE proscenia_engine)
    endif()
    proscenia_apply_warnings(proscenia_tests)
    add_test(NAME proscenia_tests COMMAND proscenia_tests)

    if(TARGET proscenia_backend_il2cpp_wire)
        add_executable(test_il2cpp_wire tests/test_il2cpp_wire.cpp)
        target_link_libraries(test_il2cpp_wire PRIVATE
            proscenia_backend_il2cpp_wire proscenia_engine ${CMAKE_DL_LIBS})
        if(PROSCENIA_WIRE_DLLHOST_LIB)
            target_compile_definitions(test_il2cpp_wire PRIVATE
                PROSCENIA_TEST_WIRE_DLLHOST_LIB="${PROSCENIA_WIRE_DLLHOST_LIB}")
        endif()
        proscenia_apply_warnings(test_il2cpp_wire)
        add_test(NAME il2cpp_wire COMMAND test_il2cpp_wire)
    endif()

    if(NOT WIN32)
        add_library(steam_stub_158 SHARED tests/steamworks_stub.c)
        target_compile_definitions(steam_stub_158 PRIVATE STEAM_STUB_ERA=158)
        proscenia_apply_warnings(steam_stub_158)

        add_library(steam_stub_159 SHARED tests/steamworks_stub.c)
        target_compile_definitions(steam_stub_159 PRIVATE STEAM_STUB_ERA=159)
        proscenia_apply_warnings(steam_stub_159)

        add_library(steam_stub_161 SHARED tests/steamworks_stub.c)
        target_compile_definitions(steam_stub_161 PRIVATE STEAM_STUB_ERA=161)
        proscenia_apply_warnings(steam_stub_161)

        add_executable(test_steamworks_provider
            tools/proscenia_player/steamworks_dylib_provider.cpp
            tests/test_steamworks_provider.cpp)
        target_include_directories(test_steamworks_provider PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/proscenia_player)
        target_link_libraries(test_steamworks_provider PRIVATE
            proscenia_script_abi ${CMAKE_DL_LIBS})
        proscenia_apply_warnings(test_steamworks_provider)
        add_test(NAME steamworks_provider
            COMMAND test_steamworks_provider
                $<TARGET_FILE:steam_stub_158>
                $<TARGET_FILE:steam_stub_159>
                $<TARGET_FILE:steam_stub_161>)
    endif()

    set(PROSCENIA_WIRE_DLLHOST_LIB "" CACHE FILEPATH "Optional path to libwire_dllhost.{dylib,so} for ctest")
    set(PROSCENIA_WIRE_TEST_DLL "" CACHE FILEPATH "Optional path to PE32+ test DLL for wire_dllhost ctest")
    if(PROSCENIA_WIRE_DLLHOST_LIB AND PROSCENIA_WIRE_TEST_DLL)
        add_executable(test_wire_dllhost tests/test_wire_dllhost.cpp)
        target_include_directories(test_wire_dllhost PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/leanclr)
        target_link_libraries(test_wire_dllhost PRIVATE ${CMAKE_DL_LIBS})
        proscenia_apply_warnings(test_wire_dllhost)
        add_test(NAME wire_dllhost_c_abi
            COMMAND test_wire_dllhost "${PROSCENIA_WIRE_DLLHOST_LIB}" "${PROSCENIA_WIRE_TEST_DLL}")

        add_executable(test_wire_dllhost_provider
            src/script_backends/leanclr/wire_dllhost_provider.cpp
            tests/test_wire_dllhost_provider.cpp)
        target_compile_definitions(test_wire_dllhost_provider PRIVATE LEANCLR_STATIC=1)
        target_include_directories(test_wire_dllhost_provider PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/wire_dllhost_stub
            ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/leanclr)
        target_link_libraries(test_wire_dllhost_provider PRIVATE ${CMAKE_DL_LIBS})
        proscenia_apply_warnings(test_wire_dllhost_provider)
        add_test(NAME wire_dllhost_provider
            COMMAND test_wire_dllhost_provider "${PROSCENIA_WIRE_DLLHOST_LIB}" "${PROSCENIA_WIRE_TEST_DLL}")
    endif()

    if(TARGET proscenia_backend_mono)
        add_library(mono_stub SHARED tests/mono_stub.c)
        target_include_directories(mono_stub PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/script_backends/mono)
        proscenia_apply_warnings(mono_stub)

        add_executable(test_mono_backend tests/test_mono_backend.cpp)
        target_link_libraries(test_mono_backend PRIVATE
            proscenia_backend_mono proscenia_script_abi ${CMAKE_DL_LIBS})
        if(PROSCENIA_FFI_INCLUDE_DIR AND PROSCENIA_FFI_LIBRARY)
            target_compile_definitions(test_mono_backend PRIVATE PROSCENIA_HAS_LIBFFI=1)
        endif()
        proscenia_apply_warnings(test_mono_backend)
        add_test(NAME mono_backend
            COMMAND test_mono_backend $<TARGET_FILE:mono_stub>)
    endif()

    if(PROSCENIA_LEANCLR_DIR AND PROSCENIA_LEANCLR_BUILD_DIR AND NOT IOS AND NOT EMSCRIPTEN AND NOT WIN32)
        add_library(test_leanclr_aot_fixture MODULE tests/test_leanclr_aot_fixture.cpp)
        target_include_directories(test_leanclr_aot_fixture SYSTEM PRIVATE
            ${PROSCENIA_LEANCLR_DIR}/src/runtime)
        target_compile_definitions(test_leanclr_aot_fixture PRIVATE LEANCLR_STATIC)
        if(APPLE)
            target_link_options(test_leanclr_aot_fixture PRIVATE "-undefined" "dynamic_lookup")
        else()
            target_link_options(test_leanclr_aot_fixture PRIVATE "-Wl,--allow-shlib-undefined")
        endif()
        proscenia_apply_warnings(test_leanclr_aot_fixture)

        add_executable(test_leanclr_aot_dynamic tests/test_leanclr_aot_dynamic.cpp)
        target_link_libraries(test_leanclr_aot_dynamic PRIVATE
            proscenia_backend_leanclr proscenia_script_abi ${CMAKE_DL_LIBS})
        set_target_properties(test_leanclr_aot_dynamic PROPERTIES ENABLE_EXPORTS ON)
        if(APPLE)
            target_link_options(test_leanclr_aot_dynamic PRIVATE
                "-Wl,-force_load,${PROSCENIA_LEANCLR_BUILD_DIR}/libleanclr.a")
        else()
            target_link_options(test_leanclr_aot_dynamic PRIVATE
                "-Wl,--whole-archive" "${PROSCENIA_LEANCLR_BUILD_DIR}/libleanclr.a"
                "-Wl,--no-whole-archive")
        endif()
        proscenia_apply_warnings(test_leanclr_aot_dynamic)

        add_test(NAME leanclr_aot_dynamic_forbid
            COMMAND test_leanclr_aot_dynamic $<TARGET_FILE:test_leanclr_aot_fixture> forbid)
        add_test(NAME leanclr_aot_dynamic_allow
            COMMAND test_leanclr_aot_dynamic $<TARGET_FILE:test_leanclr_aot_fixture> allow)
    endif()
endif()
