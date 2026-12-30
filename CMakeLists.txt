cmake_minimum_required(VERSION 3.25)
project(ExoGen VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "ExoGen is Windows-only.")
endif()

# ---------------------------------------------------------------------------
# CRITICAL: match vcpkg's x64-windows-static triplet.
# That triplet builds dependencies with the STATIC CRT (MT, /MT).
# If our own targets use the default dynamic CRT (MD), the linker will
# produce LNK2038 "mismatch detected for 'RuntimeLibrary'".
# ---------------------------------------------------------------------------
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ---------------------------------------------------------------------------
# /utf-8 — MSVC needs this for spdlog's bundled fmt Unicode literals.
# IMPORTANT: apply only to C and C++ languages — MASM (ml64) rejects /utf-8
# with warning A4018 and can fail the build.
# ---------------------------------------------------------------------------
if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:C>:/utf-8>)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

# MASM for the x64 syscall stub.
enable_language(ASM_MASM)

# ---------------------------------------------------------------------------
# MASM's ml64.exe cannot create intermediate directories — MSBuild doesn't
# create them for .asm files either. Pre-create the folder where the .obj
# will be written so the assembler step succeeds.
# ---------------------------------------------------------------------------
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/ExoGen.dir/Release/src/injector")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/ExoGen.dir/Debug/src/injector")

# ---------------------------------------------------------------------------
# Dependencies — vcpkg provides these via its CMake toolchain file.
# fmt is NOT requested: spdlog's bundled copy is used (default-features off).
# nlohmann-json is NOT requested: config uses a simple key=value format.
# Nuklear is vendored (single-header) under src/thirdparty/nuklear — no
# package dependency; each backend is compiled into its own TU.
# ---------------------------------------------------------------------------
find_package(minhook CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Version resources (icon + ProductVersion metadata) — signed-style identity
# for the executables. Generated from .rc.in templates so the version string
# stays in ONE place (project VERSION).
# ---------------------------------------------------------------------------
set(EXOGEN_VERSION_RC
    "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
set(EXOGEN_ICON_ABS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon.ico")
configure_file(src/app/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
configure_file(src/core/core.rc.in "${CMAKE_CURRENT_BINARY_DIR}/core.rc" @ONLY)

# ---------------------------------------------------------------------------
# ExoGen.dll — the injected core
# ---------------------------------------------------------------------------
set(EXOGEN_CORE_SOURCES
    src/core/dllmain.cpp
    src/core/core.cpp
    src/core/hooks.cpp
    src/core/roblox.cpp
    src/core/console.cpp
    src/core/offset_scanner.cpp
    src/core/offsets.cpp
    src/core/offset_profiles.cpp
    src/ipc/client.cpp
    src/unc/environment.cpp
    src/unc/lua_api.cpp
    src/unc/unc_functions.cpp
    src/unc/closure_utils.cpp
    src/unc/fs.cpp
    src/unc/http.cpp
    src/gui/gui.cpp
    src/gui/nuklear_d3d11.cpp
    src/utils/memory.cpp
    src/utils/config.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/core.rc"
)

add_library(ExoGenCore SHARED ${EXOGEN_CORE_SOURCES})

set_target_properties(ExoGenCore PROPERTIES
    OUTPUT_NAME "ExoGen"
    PREFIX ""
)

target_include_directories(ExoGenCore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_definitions(ExoGenCore PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    EXOGEN_VERSION="${PROJECT_VERSION}"
    # Nuklear feature gates. The D3D11/GDI backends and the application
    # use nk_labelf (STANDARD_VARARGS), the draw-list API
    # (nk_convert/nk_draw_foreach/NK_VERTEX_* — VERTEX_BUFFER_OUTPUT) and
    # struct nk_font_atlas (FONT_BAKING). Without these the symbols are
    # #ifdef'd out of nuklear.h and the backends fail to compile.
    NK_INCLUDE_FIXED_TYPES
    NK_INCLUDE_STANDARD_IO
    NK_INCLUDE_STANDARD_VARARGS
    NK_INCLUDE_DEFAULT_ALLOCATOR
    NK_INCLUDE_VERTEX_BUFFER_OUTPUT
    NK_INCLUDE_FONT_BAKING
    NK_INCLUDE_DEFAULT_FONT
)

target_link_libraries(ExoGenCore PRIVATE
    minhook::minhook
    spdlog::spdlog
    d3d11.lib
    dxgi.lib
    d3dcompiler.lib
    winhttp.lib
    user32.lib
    psapi.lib
    version.lib
)

# ---------------------------------------------------------------------------
# ExoGen.exe — the desktop GUI host (injector + script editor + IPC server)
# ---------------------------------------------------------------------------
set(EXOGEN_EXE_SOURCES
    src/app/main.cpp
    src/gui/nuklear_gdi.cpp
    src/injector/injector.cpp
    src/injector/process.cpp
    src/injector/syscall.cpp
    src/injector/syscall.asm
    src/ipc/server.cpp
    src/core/console.cpp
    src/core/offset_profiles.cpp
    src/utils/config.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
)

add_executable(ExoGen ${EXOGEN_EXE_SOURCES})

set_target_properties(ExoGen PROPERTIES
    OUTPUT_NAME "ExoGen"
    WIN32_EXECUTABLE TRUE
)
target_include_directories(ExoGen PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(ExoGen PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    WINVER=0x0600
    _WIN32_WINNT=0x0600
    EXOGEN_VERSION="${PROJECT_VERSION}"
    # Nuklear feature gates (see ExoGenCore above).
    NK_INCLUDE_FIXED_TYPES
    NK_INCLUDE_STANDARD_IO
    NK_INCLUDE_STANDARD_VARARGS
    NK_INCLUDE_DEFAULT_ALLOCATOR
    NK_INCLUDE_VERTEX_BUFFER_OUTPUT
    NK_INCLUDE_FONT_BAKING
    NK_INCLUDE_DEFAULT_FONT
)

target_link_libraries(ExoGen PRIVATE
    spdlog::spdlog
    gdi32
    dwmapi
    user32
    psapi
    shell32
)

# Require admin.
target_link_options(ExoGen PRIVATE
    "/MANIFESTUAC:\"level='requireAdministrator' uiAccess='false'\""
)

install(TARGETS ExoGen ExoGenCore
    RUNTIME DESTINATION ./
    LIBRARY DESTINATION ./
)

install(DIRECTORY assets/ DESTINATION assets/ OPTIONAL)
install(FILES README.md DESTINATION ./)
