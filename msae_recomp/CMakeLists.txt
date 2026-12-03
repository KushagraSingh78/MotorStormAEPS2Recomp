cmake_minimum_required(VERSION 3.21)

# MotorStorm: Arctic Edge (PS2/PAL, SCES_555.73) — static recompilation host project.
#
# Target layout (strict separation, see STATUS.md):
#   msae_recompiled (STATIC) <- msae_recomp/src/recompiled/   GENERATED code (ps2xRecomp output)
#   msae_recomp     (EXE)     <- msae_recomp/src/runtime/     hand-written host layer
#
# The PS2Recomp runtime (ps2_runtime, ps2_iop, raylib, ffmpeg) is consumed as
# PREBUILT imported libraries from the PS2Recomp build tree. We deliberately do
# NOT add_subdirectory(PS2Recomp): its CMake scripts assume PS2Recomp is the
# root project (CMAKE_SOURCE_DIR references), and the import keeps generated vs
# hand-written vs third-party strictly separated.

project(msae_recomp VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
set(PS2X_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../PS2Recomp/out/build"
    CACHE PATH "PS2Recomp build tree that contains prebuilt ps2_runtime/ps2_iop/raylib")

set(MSAE_GAME_ELF "${CMAKE_CURRENT_SOURCE_DIR}/../game_data/SCES_555.73"
    CACHE PATH "Guest ELF passed to the recompiled game at boot (overridable via argv)")

option(MSAE_WERROR "Treat warnings as errors for hand-written runtime code" OFF)
option(MSAE_COPY_GAME_DATA "Stage game_data (ELF/IRX/PAKs) beside the executable for portable runs" OFF)
option(MSAE_ENABLE_TRACY "Enable Tracy profiler client" OFF)
option(MSAE_ENABLE_PDB "Emit Release PDB symbols for profiling" ON)

if(NOT EXISTS "${PS2X_BUILD_DIR}")
    message(FATAL_ERROR
        "PS2Recomp build tree not found: ${PS2X_BUILD_DIR}\n"
        "Build it first:\n"
        "  cmake -S ../PS2Recomp -B ../PS2Recomp/out/build -G \"Visual Studio 17 2022\" -A x64\n"
        "  cmake --build ../PS2Recomp/out/build --config Release")
endif()

# ---------------------------------------------------------------------------
# Imported third-party/runtime libraries from the PS2Recomp build tree.
# We standardize on the Release configuration of that tree.
# ---------------------------------------------------------------------------
set(PS2X_LIB_CONFIG "Release")

function(msae_find_imported_lib out_var search_root name)
    file(GLOB_RECURSE candidates
        "${search_root}/${name}.lib"
    )
    list(FILTER candidates INCLUDE REGEX "/${PS2X_LIB_CONFIG}/[^/]*\\.lib$")
    list(REMOVE_DUPLICATES candidates)
    if(NOT candidates)
        message(FATAL_ERROR "Imported library ${name}.lib (${PS2X_LIB_CONFIG}) not found under ${search_root}. Build PS2Recomp first.")
    endif()
    list(GET candidates 0 first)
    set(${out_var} "${first}" PARENT_SCOPE)
endfunction()

msae_find_imported_lib(PS2X_PS2_RUNTIME_LIB "${PS2X_BUILD_DIR}/ps2xRuntime" ps2_runtime)
msae_find_imported_lib(PS2X_PS2_IOP_LIB    "${PS2X_BUILD_DIR}/ps2xIOP"      ps2_iop)
msae_find_imported_lib(PS2X_RAYLIB_LIB     "${PS2X_BUILD_DIR}/_deps"       raylib)
msae_find_imported_lib(PS2X_GLFW_LIB       "${PS2X_BUILD_DIR}/_deps"       glfw)

set(PS2X_RUNTIME_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../PS2Recomp/ps2xRuntime")
set(PS2X_IOP_SRC     "${CMAKE_CURRENT_SOURCE_DIR}/../PS2Recomp/ps2xIOP")

add_library(ps2x_runtime_imported STATIC IMPORTED)
set_target_properties(ps2x_runtime_imported PROPERTIES
    IMPORTED_LOCATION "${PS2X_PS2_RUNTIME_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES
        "${PS2X_RUNTIME_SRC}/include;${PS2X_RUNTIME_SRC}/src/lib/Kernel"
)

add_library(ps2x_iop_imported STATIC IMPORTED)
set_target_properties(ps2x_iop_imported PROPERTIES
    IMPORTED_LOCATION "${PS2X_PS2_IOP_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${PS2X_IOP_SRC}/include"
)

add_library(ps2x_raylib_imported STATIC IMPORTED)
set_target_properties(ps2x_raylib_imported PROPERTIES
    IMPORTED_LOCATION "${PS2X_RAYLIB_LIB}"
    # raylib (PLATFORM_DESKTOP) statically embeds its GLFW build.
    INTERFACE_LINK_LIBRARIES ps2x_glfw_imported
)

add_library(ps2x_glfw_imported STATIC IMPORTED)
set_target_properties(ps2x_glfw_imported PROPERTIES
    IMPORTED_LOCATION "${PS2X_GLFW_LIB}"
)

# FFmpeg prebuilt shared libs (downloaded by the PS2Recomp runtime build on WIN32).
set(PS2X_FFMPEG_DIR "${PS2X_BUILD_DIR}/ThirdParty/ffmpeg-prefix/src/ffmpeg_external")
if(EXISTS "${PS2X_FFMPEG_DIR}/bin/avcodec.lib")
    add_library(ps2x_ffmpeg INTERFACE)
    target_include_directories(ps2x_ffmpeg INTERFACE "${PS2X_FFMPEG_DIR}/include")
    target_link_directories(ps2x_ffmpeg INTERFACE "${PS2X_FFMPEG_DIR}/bin")
    target_link_libraries(ps2x_ffmpeg INTERFACE
        avcodec avformat avutil swresample swscale
        bcrypt secur32 ws2_32 user32 advapi32 ole32 shell32
    )
else()
    message(FATAL_ERROR "FFmpeg import libs missing under ${PS2X_FFMPEG_DIR}. Build PS2Recomp (WIN32 fetches a prebuilt FFmpeg).")
endif()

# ---------------------------------------------------------------------------
# Generated recompiled game code (NEVER hand-edited).
# ---------------------------------------------------------------------------
file(GLOB_RECURSE MSAE_RECOMPILED_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recompiled/*.cpp"
)

if(NOT MSAE_RECOMPILED_SOURCES)
    message(FATAL_ERROR
        "No generated sources under src/recompiled/. Run the pipeline first:\n"
        "  ../PS2Recomp/out/build/ps2xAnalyzer/Release/ps2_analyzer ../game_data/SCES_555.73 recomp.toml\n"
        "  ../PS2Recomp/out/build/ps2xRecomp/Release/ps2_recomp recomp.toml")
endif()

add_library(msae_recompiled STATIC ${MSAE_RECOMPILED_SOURCES})

target_include_directories(msae_recompiled PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recompiled"
)
target_link_libraries(msae_recompiled PUBLIC
    ps2x_runtime_imported
    ps2x_iop_imported
)

# Generated code must compile quietly: it is machine-produced and must not be
# blocked by host-side warning policies. No /WX, reduced warning level.
if(MSVC)
    target_compile_options(msae_recompiled PRIVATE /W3 /permissive- /MP)
    # Enable Release AVX2, inlining, COMDAT folding, and stack-check elimination (keep /fp:precise; omit /GL so LTCG link stays fast).
    target_compile_options(msae_recompiled PRIVATE
        $<$<CONFIG:Release>:/O2 /Ob2 /Oi /Gy /Gw /GF /Zc:inline /arch:AVX2 /GS- /Qspectre->
    )
    if(MSAE_ENABLE_PDB)
        target_compile_options(msae_recompiled PRIVATE $<$<CONFIG:Release>:/Zi /FS>)
    endif()
endif()

# Unity-build the generated corpus in Release for faster builds.
# Only register_functions.cpp carries an anonymous-namespace initializer; every
# per-function file is a pure globally-unique definition, so batching is safe.
set(MSAE_UNITY_BATCH_SIZE "16" CACHE STRING "Unity build batch size for msae_recompiled")
set_target_properties(msae_recompiled PROPERTIES
    UNITY_BUILD ON
    UNITY_BUILD_BATCH_SIZE "${MSAE_UNITY_BATCH_SIZE}"
)
set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recompiled/register_functions.cpp"
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION TRUE
)

# Heavy headers included by every generated TU; precompile them once per target.
if(MSVC)
    target_precompile_headers(msae_recompiled PRIVATE
        "${PS2X_RUNTIME_SRC}/include/ps2_runtime_macros.h"
        "${PS2X_RUNTIME_SRC}/include/ps2_runtime.h"
    )
endif()

# ---------------------------------------------------------------------------
# Hand-written host runtime (entry point, windowing, config).
# ---------------------------------------------------------------------------
file(GLOB MSAE_RUNTIME_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/*.cpp"
)

set(MSAE_DECOMP_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_audio_3d.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_camera.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_camera_ctrl.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_collision.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_culling.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_custom_music.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_decomp_init.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_frame_pacing.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_lighting.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_menu_ui.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_music_stream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_postfx.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_render_buckets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_reverb.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_shadows.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_sound_bank.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_vehicle_skin.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp/msae_voice_mixer.cpp"
)

add_executable(msae_recomp ${MSAE_RUNTIME_SOURCES} ${MSAE_DECOMP_SOURCES})

target_include_directories(msae_recomp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/decomp"
    "${PS2X_BUILD_DIR}/_deps/raylib-src/src"
)

target_link_libraries(msae_recomp PRIVATE
    msae_recompiled
    ps2x_runtime_imported
    ps2x_iop_imported
    ps2x_raylib_imported
    ps2x_ffmpeg
)

set(MSAE_PGO_MODE "OFF" CACHE STRING "MSVC PGO mode: OFF, GEN, USE")
set_property(CACHE MSAE_PGO_MODE PROPERTY STRINGS "OFF" "GEN" "USE")

if(MSVC)
    # Strict warnings for the hand-written layer only.
    target_compile_options(msae_recomp PRIVATE /W4 /permissive- /Zc:preprocessor /MP)
    if(MSAE_WERROR)
        target_compile_options(msae_recomp PRIVATE /WX)
    endif()
    target_compile_options(msae_recomp PRIVATE
        $<$<CONFIG:Release>:/O2 /Ob2 /Oi /GL /Gy /Gw /GF /Zc:inline /arch:AVX2 /GS- /Qspectre->
    )
    set(_msae_pgo_link_flags "/LTCG")
    if(MSAE_PGO_MODE STREQUAL "GEN")
        set(_msae_pgo_link_flags "/LTCG:PGI" "/PGD:$<TARGET_FILE_DIR:msae_recomp>/msae_recomp.pgd")
    elseif(MSAE_PGO_MODE STREQUAL "USE")
        set(_msae_pgo_link_flags "/LTCG:PGO" "/PGD:$<TARGET_FILE_DIR:msae_recomp>/msae_recomp.pgd")
    endif()
    if(MSAE_ENABLE_PDB)
        target_compile_options(msae_recomp PRIVATE $<$<CONFIG:Release>:/Zi /FS>)
        target_link_options(msae_recomp PRIVATE $<$<CONFIG:Release>:/DEBUG ${_msae_pgo_link_flags} /cgthreads:8 /OPT:REF /OPT:ICF>)
    else()
        target_link_options(msae_recomp PRIVATE $<$<CONFIG:Release>:${_msae_pgo_link_flags} /cgthreads:8 /OPT:REF /OPT:ICF>)
    endif()
    # raylib's CloseWindow() collides with winuser's CloseWindow(HWND) on x64.
    target_link_options(msae_recomp PRIVATE /FORCE:MULTIPLE)
    target_link_libraries(msae_recomp PRIVATE opengl32 gdi32 winmm dbghelp)
endif()
if(MSAE_ENABLE_TRACY)
    target_include_directories(msae_recomp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../tools/tracy_src/public")
    target_compile_definitions(msae_recomp PRIVATE TRACY_ENABLE=1 TRACY_ON_DEMAND=1)
    if(WIN32)
        target_link_libraries(msae_recomp PRIVATE ws2_32)
    endif()
endif()

# Stage the FFmpeg runtime DLLs beside the executable (imports only).
# avcodec-61.dll links against libwebp/jxl/brotli/zlib codec DLLs from the same
# prebuilt package, so copy the complete bin/*.dll set (upstream does the same
# via CopyFfmpegDlls.cmake). Staging only the five av* DLLs leaves the process
# unable to start (0xC0000135) before any logging runs.
file(GLOB PS2X_FFMPEG_RUNTIME_DLLS "${PS2X_FFMPEG_DIR}/bin/*.dll")
if(NOT PS2X_FFMPEG_RUNTIME_DLLS)
    message(FATAL_ERROR "No FFmpeg runtime DLLs found under ${PS2X_FFMPEG_DIR}/bin")
endif()
add_custom_command(TARGET msae_recomp POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
        "-Dsource_dir=${PS2X_FFMPEG_DIR}/bin"
        "-Ddest_dir=$<TARGET_FILE_DIR:msae_recomp>"
        -P "${PS2X_RUNTIME_SRC}/cmake/CopyFfmpegDlls.cmake"
    VERBATIM
)

# Stage the game data for portable runs when requested.
if(MSAE_COPY_GAME_DATA)
    add_custom_command(TARGET msae_recomp POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/../game_data"
            "$<TARGET_FILE_DIR:msae_recomp>/game_data"
        VERBATIM
    )
endif()

# Compile-time fallback when no ELF path is passed on the command line.
# (Forward slashes keep the embedded path valid on MSVC.)
string(REPLACE "\\" "/" MSAE_GAME_ELF_FORWARD "${MSAE_GAME_ELF}")
target_compile_definitions(msae_recomp PRIVATE
    MSAE_DEFAULT_GAME_ELF="${MSAE_GAME_ELF_FORWARD}"
)
