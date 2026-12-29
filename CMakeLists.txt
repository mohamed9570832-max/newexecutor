cmake_minimum_required(VERSION 3.25)
project(RobRush VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "RobRush is Windows-only.")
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
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/RobRush.dir/Release/src/injector")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/RobRush.dir/Debug/src/injector")

# ---------------------------------------------------------------------------
# Dependencies — vcpkg provides these via its CMake toolchain file.
# fmt is NOT requested: spdlog's bundled copy is used (default-features off).
# nlohmann-json is NOT requested: config uses a simple key=value format.
# ---------------------------------------------------------------------------
find_package(imgui CONFIG REQUIRED)
find_package(minhook CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Version resources (icon + ProductVersion metadata) — signed-style identity
# for the executables. Generated from .rc.in templates so the version string
# stays in ONE place (project VERSION).
# ---------------------------------------------------------------------------
set(ROBRUSH_VERSION_RC
    "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
set(ROBRUSH_ICON_ABS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon.ico")
configure_file(src/app/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
configure_file(src/core/core.rc.in "${CMAKE_CURRENT_BINARY_DIR}/core.rc" @ONLY)

# ---------------------------------------------------------------------------
# RobRush.dll — the injected core
# ---------------------------------------------------------------------------
set(ROBRUSH_CORE_SOURCES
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
    src/gui/theme.cpp
    src/utils/memory.cpp
    src/utils/config.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/core.rc"
)

add_library(RobRushCore SHARED ${ROBRUSH_CORE_SOURCES})

set_target_properties(RobRushCore PROPERTIES
    OUTPUT_NAME "RobRush"
    PREFIX ""
)

target_include_directories(RobRushCore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_definitions(RobRushCore PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    ROBRUSH_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(RobRushCore PRIVATE
    imgui::imgui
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
# RobRush.exe — the desktop GUI host (injector + script editor + IPC server)
# ---------------------------------------------------------------------------
set(ROBRUSH_EXE_SOURCES
    src/app/main.cpp
    src/thirdparty/TextEdit/TextEditor.cpp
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

add_executable(RobRush ${ROBRUSH_EXE_SOURCES})

set_target_properties(RobRush PROPERTIES
    OUTPUT_NAME "RobRush"
    WIN32_EXECUTABLE TRUE
)
target_include_directories(RobRush PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/thirdparty/TextEdit
)

target_compile_definitions(RobRush PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    ROBRUSH_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(RobRush PRIVATE
    imgui::imgui
    spdlog::spdlog
    d3d11.lib
    dxgi.lib
    dwmapi.lib
    user32.lib
    psapi.lib
    shell32.lib
)

# Require admin.
target_link_options(RobRush PRIVATE
    "/MANIFESTUAC:\"level='requireAdministrator' uiAccess='false'\""
)

install(TARGETS RobRush RobRushCore
    RUNTIME DESTINATION ./
    LIBRARY DESTINATION ./
)

install(DIRECTORY assets/ DESTINATION assets/ OPTIONAL)
install(FILES README.md DESTINATION ./)
