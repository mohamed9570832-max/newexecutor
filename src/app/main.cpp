// RobRush.exe — modern desktop GUI (host process).
//
// One dark, docked-style window with six tabs:
//   Injector — attach to Roblox and manual-map RobRush.dll
//   Editor   — write Luau, execute it inside the injected core over IPC
//   Scripts  — browse the workspace scripts folder
//   Console  — unified log: host output + mirrored core output
//   Offsets  — live calibration report from the running build
//   Settings — config.ini editor (hotkey, timeouts, folders...)
//
// The DLL inside Roblox connects back over \\.\pipe\RobRushIPC (see
// src/ipc/). While the EXE runs it is the pipe server; the DLL mirrors its
// console, reports offsets and executes scripts sent from this UI.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <shellapi.h>
#include <dwmapi.h>

#include <d3d11.h>
#include <dxgi.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_stdlib.h>

#include "TextEditor.h"  // vendored ImGuiColorTextEdit (Lua editor)

#include <spdlog/spdlog.h>
#include <spdlog/sinks/base_sink.h>

#include "core/console.hpp"
#include "core/offset_profiles.hpp"
#include "injector/injector.hpp"
#include "injector/process.hpp"
#include "ipc/protocol.hpp"
#include "ipc/server.hpp"
#include "utils/config.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam,
                                                             LPARAM lParam);

#ifndef ROBRUSH_VERSION
#define ROBRUSH_VERSION "1.0.0"
#endif

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// D3D / ImGui plumbing
// ---------------------------------------------------------------------------

namespace {

ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
HWND g_hwnd = nullptr;
bool g_running = true;
ImFont* g_font_title = nullptr;
ImFont* g_font_mono = nullptr;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();

// Dark titlebar only — the glass look is painted inside the window, which
// renders identically on every machine (no DWM backdrop dependency).
void EnableGlassWindow(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (g_pd3dDevice && wParam != SIZE_MINIMIZED && g_pSwapChain) {
                CleanupRenderTarget();
                g_pSwapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam),
                                            DXGI_FORMAT_UNKNOWN, 0);
                CreateRenderTarget();
            }
            return 0;
        case WM_DESTROY:
            g_running = false;
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

bool CreateDeviceD3D(HWND hWnd) {
    D3D_FEATURE_LEVEL feature_level;

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[1] = {D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1,
        D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &feature_level,
        &g_pd3dDeviceContext);
    if (FAILED(hr)) {
        // Software render fallback: the GUI must open even on machines with
        // broken/remote-display graphics drivers.
        char hrbuf[16];
        snprintf(hrbuf, sizeof(hrbuf), "0x%08X", static_cast<unsigned>(hr));
        Console::Warn(std::string("GPU device failed (hr=") + hrbuf +
                      ") — retrying with WARP");
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1,
            D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice,
            &feature_level, &g_pd3dDeviceContext);
    }
    if (FAILED(hr) || !g_pSwapChain || !g_pd3dDevice) {
        char hrbuf[16];
        snprintf(hrbuf, sizeof(hrbuf), "0x%08X", static_cast<unsigned>(hr));
        Console::Error(std::string("D3D11 init failed (hr=") + hrbuf + ")");
        return false;
    }

    CreateRenderTarget();
    return g_mainRenderTargetView != nullptr;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget() {
    if (!g_pSwapChain) return;
    ID3D11Texture2D* back_buffer = nullptr;
    g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                            reinterpret_cast<LPVOID*>(&back_buffer));
    if (back_buffer && g_pd3dDevice) {
        g_pd3dDevice->CreateRenderTargetView(back_buffer, nullptr,
                                             &g_mainRenderTargetView);
        back_buffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Helpers shared with the injector CLI days
// ---------------------------------------------------------------------------

bool IsAdmin() {
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID adminGroup = nullptr;
    if (!AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                  &adminGroup)) {
        return false;
    }
    BOOL isAdmin = FALSE;
    CheckTokenMembership(nullptr, adminGroup, &isAdmin);
    FreeSid(adminGroup);
    return isAdmin != FALSE;
}

fs::path ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

fs::path DllPath() { return ExeDir() / L"RobRush.dll"; }

fs::path WorkspaceDir() {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    fs::path root;
    if (appdata) {
        root = fs::path(appdata) / L"RobRush";
        free(appdata);
    } else {
        root = fs::temp_directory_path() / "RobRush";
    }
    std::error_code ec;
    fs::create_directories(root / "workspace", ec);
    return root / "workspace";
}

fs::path ScriptsDir() {
    auto& cfg = Config::Get();
    fs::path dir = WorkspaceDir() / cfg.scripts_folder;
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

// The injected core runs from a manual-mapped image that the Windows loader
// does not know about, so it cannot locate the bundled profiles next to
// RobRush.exe. Seed them into the per-user profile dir (which the core does
// search) without overwriting any user-dropped dump of the same name.
void SeedBundledOffsetProfiles() {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    fs::path user_dir = appdata ? fs::path(appdata) / L"RobRush" / L"offsets_profiles"
                                : fs::temp_directory_path() / "RobRush" / "offsets_profiles";
    if (appdata) free(appdata);

    std::error_code ec;
    fs::create_directories(user_dir, ec);
    const fs::path bundled_dirs[] = {ExeDir() / L"assets" / L"offsets",
                                     ExeDir() / L"offsets"};
    for (const auto& dir : bundled_dirs) {
        if (!fs::is_directory(dir, ec)) continue;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec || !entry.is_regular_file(ec)) continue;
            auto ext = entry.path().extension().wstring();
            for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
            if (ext != L".txt" && ext != L".dump") continue;
            fs::path dst = user_dir / entry.path().filename();
            if (fs::exists(dst, ec)) continue;  // user copy wins
            fs::copy_file(entry.path(), dst, fs::copy_options::none, ec);
        }
    }
}

// ---------------------------------------------------------------------------
// App state shared with IPC threads
// ---------------------------------------------------------------------------

std::mutex g_ipc_mu;
std::string g_core_status = "Core not attached";
std::string g_offsets_report;

std::atomic<bool> g_injecting{false};
DWORD g_injected_pid = 0;
DWORD g_auto_attempt_pid = 0;  // pid we already auto-tried (success or failure)
bool g_admin = false;

std::string g_editor;  // kept in sync for scripts-tab handoff
std::string g_active_script = "script.lua";
std::vector<std::string> g_scripts;
bool g_autoscroll = true;
bool g_auto_inject = false;

// Lua code editor (ImGuiColorTextEdit): line numbers, syntax highlighting,
// undo stack, bracket matching.
TextEditor g_text_editor;

constexpr const wchar_t* kTargetProcess = L"RobloxPlayerBeta.exe";

void HandleIpc(const std::string& msg) {
    std::string cmd, rest;
    IPC::SplitCommand(msg, cmd, rest);

    if (cmd == IPC::Msg::kHello) {
        Console::Info("Core attached (RobRush.dll v" + rest + ")");
        IPC::SendToDll(IPC::Msg::kReqOffsets);  // populate the Offsets tab
    } else if (cmd == IPC::Msg::kLog) {
        // LOG\t<LEVEL>\t<line>
        auto t1 = rest.find('\t');
        if (t1 == std::string::npos) return;
        std::string level = rest.substr(0, t1);
        std::string line = rest.substr(t1 + 1);
        if (level == "WARN") Console::Warn("[core] " + line);
        else if (level == "ERROR") Console::Error("[core] " + line);
        else if (level == "INFO") Console::Info("[core] " + line);
        else Console::Log("[core] " + line);
    } else if (cmd == IPC::Msg::kStatus) {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        g_core_status = rest;
    } else if (cmd == IPC::Msg::kOffsets) {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        g_offsets_report = rest;
    }
}

// ---------------------------------------------------------------------------
// Injection
// ---------------------------------------------------------------------------

void DoInject(DWORD pid) {
    bool expected = false;
    if (!g_injecting.compare_exchange_strong(expected, true)) return;

    auto dll = DllPath();
    Console::Info("Opening Roblox (pid " + std::to_string(pid) + ")...");
    HANDLE hProcess = Process::Open(pid);
    if (!hProcess) {
        Console::Error("OpenProcess failed (error " +
                       std::to_string(GetLastError()) + ")");
        g_injecting = false;
        return;
    }

    Console::Info("Manual-mapping " + dll.filename().string() + "...");
    bool ok = Injector::ManualMap(hProcess, dll);
    Process::Close(hProcess);

    if (ok) {
        g_injected_pid = pid;
        Console::Info("Injection complete — the core will connect to this window");
    } else {
        Console::Error("Injection failed — check the console for details");
    }
    g_injecting = false;
}

// Run the injector on a worker thread with full exception isolation: an
// uncaught exception in any thread calls std::terminate and would kill the
// whole GUI. This was the "app closes when I inject" bug.
void StartInject(DWORD pid) {
    std::thread([pid]() {
        try {
            DoInject(pid);
        } catch (const std::exception& e) {
            Console::Error(std::string("Injection error: ") + e.what());
            g_injecting = false;
        } catch (...) {
            Console::Error("Injection failed with an unknown error");
            g_injecting = false;
        }
    }).detach();
}

// ---------------------------------------------------------------------------
// Scripts folder
// ---------------------------------------------------------------------------

void RefreshScripts() {
    g_scripts.clear();
    std::error_code ec;
    fs::path dir = ScriptsDir();
    for (auto& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        auto ext = entry.path().extension().string();
        for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext != ".lua" && ext != ".luau" && ext != ".txt") continue;
        auto rel = fs::relative(entry.path(), dir, ec);
        g_scripts.push_back(rel.generic_string());
    }
    std::sort(g_scripts.begin(), g_scripts.end());
}

bool WriteScriptFile(const std::string& rel, const std::string& content) {
    try {
        fs::path dir = ScriptsDir();
        fs::path full = fs::weakly_canonical(dir) / rel;
        fs::path canon = fs::weakly_canonical(dir);
        auto rel_it = std::mismatch(canon.begin(), canon.end(), full.begin());
        if (rel_it.first != canon.end()) return false;  // path escape
        fs::create_directories(full.parent_path());
        std::ofstream f(full, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        return f.good();
    } catch (...) {
        return false;
    }
}

std::optional<std::string> ReadScriptFile(const std::string& rel) {
    try {
        fs::path dir = ScriptsDir();
        fs::path full = fs::weakly_canonical(dir) / rel;
        fs::path canon = fs::weakly_canonical(dir);
        auto rel_it = std::mismatch(canon.begin(), canon.end(), full.begin());
        if (rel_it.first != canon.end()) return std::nullopt;
        std::ifstream f(full, std::ios::binary);
        if (!f) return std::nullopt;
        std::string data((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        return data;
    } catch (...) {
        return std::nullopt;
    }
}

void ExecuteFromHost(const std::string& source, const std::string& name) {
    if (!IPC::IsConnected()) {
        Console::Error("Cannot execute '" + name +
                       "': core not attached (inject first)");
        return;
    }
    Console::Info("Executing '" + name + "' (" +
                  std::to_string(source.size()) + " bytes)...");
    IPC::SendToDll(std::string(IPC::Msg::kExec) + '\t' + source);
}

// ---------------------------------------------------------------------------
// Theme — compact "glass" dark: translucent panels over soft glow blobs
// ---------------------------------------------------------------------------

void ApplyAppTheme() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.FrameRounding = 8.0f;
    s.GrabRounding = 8.0f;
    s.ScrollbarRounding = 8.0f;
    s.TabRounding = 8.0f;
    s.PopupRounding = 10.0f;
    s.ChildRounding = 10.0f;
    s.FramePadding = ImVec2(9, 4);
    s.ItemSpacing = ImVec2(8, 6);
    s.ItemInnerSpacing = ImVec2(6, 4);
    s.WindowPadding = ImVec2(10, 10);
    s.WindowBorderSize = 0.0f;
    s.FrameBorderSize = 0.0f;
    s.ScrollbarSize = 12.0f;
    s.GrabMinSize = 8.0f;
    s.SeparatorTextBorderSize = 2.0f;

    const ImVec4 text(0.90f, 0.91f, 0.94f, 1.0f);
    const ImVec4 dim(0.50f, 0.53f, 0.60f, 1.0f);
    const ImVec4 accent(0.20f, 0.47f, 0.94f, 1.0f);         // #3378F0 electric blue
    const ImVec4 accentHi(0.28f, 0.56f, 1.0f, 1.0f);
    const ImVec4 accentLo(0.14f, 0.36f, 0.82f, 1.0f);
    const ImVec4 glass(1.0f, 1.0f, 1.0f, 0.045f);
    const ImVec4 glassHi(1.0f, 1.0f, 1.0f, 0.08f);
    const ImVec4 glassHi2(1.0f, 1.0f, 1.0f, 0.12f);
    const ImVec4 line(1.0f, 1.0f, 1.0f, 0.10f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                 = text;
    c[ImGuiCol_TextDisabled]         = dim;
    c[ImGuiCol_WindowBg]             = ImVec4(0.016f, 0.024f, 0.043f, 1.0f);  // #040B0B near-black navy
    c[ImGuiCol_ChildBg]              = glass;
    c[ImGuiCol_PopupBg]              = ImVec4(0.07f, 0.08f, 0.10f, 0.97f);
    c[ImGuiCol_Border]               = line;
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]              = glass;
    c[ImGuiCol_FrameBgHovered]       = glassHi;
    c[ImGuiCol_FrameBgActive]        = glassHi2;
    c[ImGuiCol_TitleBg]              = ImVec4(0.043f, 0.049f, 0.063f, 1.0f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.043f, 0.049f, 0.063f, 1.0f);
    c[ImGuiCol_MenuBarBg]            = glass;
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1, 1, 1, 0.25f);
    c[ImGuiCol_ScrollbarGrabActive]  = accent;
    c[ImGuiCol_CheckMark]            = accent;
    c[ImGuiCol_SliderGrab]           = accent;
    c[ImGuiCol_SliderGrabActive]     = accentHi;
    c[ImGuiCol_Button]               = glass;
    c[ImGuiCol_ButtonHovered]        = glassHi;
    c[ImGuiCol_ButtonActive]         = glassHi2;
    c[ImGuiCol_Header]               = glass;
    c[ImGuiCol_HeaderHovered]        = ImVec4(accent.x, accent.y, accent.z, 0.40f);
    c[ImGuiCol_HeaderActive]         = ImVec4(accent.x, accent.y, accent.z, 0.55f);
    c[ImGuiCol_Separator]            = line;
    c[ImGuiCol_SeparatorHovered]     = accent;
    c[ImGuiCol_SeparatorActive]      = accent;
    c[ImGuiCol_ResizeGrip]           = line;
    c[ImGuiCol_ResizeGripHovered]    = accent;
    c[ImGuiCol_ResizeGripActive]     = accent;
    c[ImGuiCol_Tab]                  = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered]           = glassHi;
    c[ImGuiCol_PlotLines]            = accent;
    c[ImGuiCol_PlotHistogram]        = accent;
    c[ImGuiCol_TableHeaderBg]        = glassHi;
    c[ImGuiCol_TableRowBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = glass;
    c[ImGuiCol_TextSelectedBg]       = ImVec4(accent.x, accent.y, accent.z, 0.30f);
    c[ImGuiCol_DragDropTarget]       = accent;

    // Selected tab: accent pill. The enum name differs across imgui versions.
#if defined(IMGUI_VERSION_NUM) && IMGUI_VERSION_NUM >= 19000
    c[ImGuiCol_TabSelected]          = accentLo;
#else
    c[ImGuiCol_TabActive]            = accentLo;
#endif
}

// Soft radial glow — layered translucent circles (fake glass backdrop).
void GlowBlob(ImDrawList* dl, const ImVec2& center, float radius,
              const ImVec4& color, int layers) {
    for (int i = layers; i >= 1; --i) {
        float t = static_cast<float>(i) / static_cast<float>(layers);
        ImVec4 cc = color;
        cc.w = color.w * (1.0f - t * 0.85f);
        dl->AddCircleFilled(center, radius * t,
                            ImGui::ColorConvertFloat4ToU32(cc), 48);
    }
}

// Accent "primary" pill button (electric blue).
bool PrimaryButton(const char* label, ImVec2 size = ImVec2(0, 0)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.47f, 0.94f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.56f, 1.0f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.36f, 0.82f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return pressed;
}

// ---------------------------------------------------------------------------
// Tabs
// ---------------------------------------------------------------------------

ImVec4 TagColor(const std::string& line) {
    if (line.rfind("[+]", 0) == 0) return ImVec4(0.20f, 0.72f, 0.45f, 1.0f);
    if (line.rfind("[!]", 0) == 0) return ImVec4(0.90f, 0.62f, 0.16f, 1.0f);
    if (line.rfind("[-]", 0) == 0) return ImVec4(0.87f, 0.32f, 0.28f, 1.0f);
    return ImVec4(0.84f, 0.86f, 0.89f, 1.0f);
}

// ---------------------------------------------------------------------------
// SaaS sidebar navigation
// ---------------------------------------------------------------------------

enum class Page { Injector, Editor, Scripts, Console, Offsets, Settings };
Page g_page = Page::Injector;

// One pill item in the left rail. Drawn manually for the modern look.
bool RailItem(const char* label, bool active, float width) {
    ImVec2 size(width, 36.0f);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImVec2 b(a.x + size.x, a.y + size.y);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::InvisibleButton(label, size);

    bool hovered = ImGui::IsItemHovered();
    if (active) {
        dl->AddRectFilled(a, b, ImGui::ColorConvertFloat4ToU32(
                                     ImVec4(0.20f, 0.47f, 0.94f, 0.30f)), 10.0f);
        dl->AddRectFilled(ImVec2(a.x, a.y + 4), ImVec2(a.x + 3, b.y - 4),
                          ImGui::ColorConvertFloat4ToU32(
                              ImVec4(0.28f, 0.56f, 1.0f, 1.0f)), 2.0f);
    } else if (hovered) {
        dl->AddRectFilled(a, b, ImGui::ColorConvertFloat4ToU32(
                                     ImVec4(1, 1, 1, 0.07f)), 10.0f);
    }

    // Dot + label, vertically centered
    ImU32 dot = ImGui::ColorConvertFloat4ToU32(
        active ? ImVec4(0.28f, 0.56f, 1.0f, 1.0f)
               : (hovered ? ImVec4(1, 1, 1, 0.9f) : ImVec4(0.50f, 0.53f, 0.60f, 0.8f)));
    dl->AddCircleFilled(ImVec2(a.x + 20.0f, (a.y + b.y) * 0.5f), 3.5f, dot, 16);
    ImGui::SetCursorScreenPos(ImVec2(a.x + 34.0f, a.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          active ? ImVec4(1, 1, 1, 1) : ImVec4(0.72f, 0.75f, 0.80f, 1.0f));
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    return ImGui::IsItemClicked();
}

void RenderRail(float width) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 5));

    struct Item { const char* label; Page page; };
    static const Item items[] = {
        {"Injector", Page::Injector}, {"Editor", Page::Editor},
        {"Scripts", Page::Scripts},  {"Console", Page::Console},
        {"Offsets", Page::Offsets},  {"Settings", Page::Settings},
    };

    // Section label
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6.0f);
    ImGui::TextDisabled("  MAIN");
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f);

    for (const auto& it : items) {
        if (RailItem(it.label, g_page == it.page, width)) g_page = it.page;
    }

    ImGui::PopStyleVar();
}


void RenderInjectorTab(float pid_poll_dt) {
    static DWORD cached_pid = 0;
    static float since_poll = 999.0f;
    since_poll += pid_poll_dt;
    if (since_poll > 1.5f) {
        since_poll = 0.0f;
        cached_pid = Process::FindByName(kTargetProcess);
    }

    // Status cards
    ImGui::BeginChild("cards", ImVec2(0, 92), true);
    float w = ImGui::GetContentRegionAvail().x / 3.0f;

    ImGui::BeginGroup();
    ImGui::TextDisabled("TARGET");
    if (cached_pid) ImGui::TextColored(ImVec4(0.20f, 0.72f, 0.45f, 1.0f), "Roblox Player");
    else ImGui::TextColored(ImVec4(0.87f, 0.32f, 0.28f, 1.0f), "Not running");
    ImGui::TextDisabled(cached_pid ? ("pid " + std::to_string(cached_pid)).c_str() : "start Roblox first");
    ImGui::EndGroup();

    ImGui::SameLine(w);
    ImGui::BeginGroup();
    ImGui::TextDisabled("DLL");
    bool dll_ok = fs::exists(DllPath());
    ImGui::TextColored(dll_ok ? ImVec4(0.20f, 0.72f, 0.45f, 1.0f) : ImVec4(0.87f, 0.32f, 0.28f, 1.0f),
                       dll_ok ? "RobRush.dll found" : "RobRush.dll missing");
    ImGui::TextDisabled("%s", DllPath().string().c_str());
    ImGui::EndGroup();

    ImGui::SameLine(2 * w);
    ImGui::BeginGroup();
    ImGui::TextDisabled("PRIVILEGES");
    ImGui::TextColored(g_admin ? ImVec4(0.20f, 0.72f, 0.45f, 1.0f) : ImVec4(0.90f, 0.62f, 0.16f, 1.0f),
                       g_admin ? "Administrator" : "Not elevated");
    ImGui::TextDisabled(g_admin ? "ready to inject" : "run as administrator");
    ImGui::EndGroup();
    ImGui::EndChild();

    // Core connection line
    bool connected = IPC::IsConnected();
    std::string status;
    {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        status = g_core_status;
    }
    if (connected) {
        ImGui::TextColored(ImVec4(0.20f, 0.72f, 0.45f, 1.0f), "CONNECTED");
        ImGui::SameLine();
        ImGui::TextWrapped("%s", status.c_str());
    } else {
        ImGui::TextColored(ImVec4(0.42f, 0.46f, 0.53f, 1.0f), "OFFLINE");
        ImGui::SameLine();
        ImGui::TextWrapped("host pipe is open; the core connects when injected");
    }
    ImGui::Separator();

    // Action row
    ImGui::BeginDisabled(!cached_pid || !fs::exists(DllPath()) || g_injecting.load());
    if (PrimaryButton("Inject RobRush.dll", ImVec2(200, 34))) {
        StartInject(cached_pid);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Auto-inject when Roblox starts", &g_auto_inject);
    if (g_injected_pid) {
        ImGui::TextDisabled("injected into pid %lu", static_cast<unsigned long>(g_injected_pid));
    }

    // Auto-inject: fire once per Roblox process, never while a run is active.
    if (g_auto_inject && cached_pid && cached_pid != g_injected_pid &&
        !g_injecting.load() && fs::exists(DllPath())) {
        StartInject(cached_pid);
    }
ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.42f, 0.46f, 0.53f, 1.0f));
    ImGui::TextWrapped(
        "Injection manual-maps the core into the Roblox process (direct syscalls, "
        "no LoadLibrary). Use the overlay hotkey inside the game, or execute "
        "scripts from the Editor tab of this window.");
    ImGui::PopStyleColor();
}

void SaveActiveScript() {
    std::string src = g_text_editor.GetText();
    if (WriteScriptFile(g_active_script, src)) {
        Console::Info("Saved scripts/" + g_active_script);
        RefreshScripts();
    } else {
        Console::Error("Save failed for scripts/" + g_active_script);
    }
}

void RenderEditorTab() {
    // Toolbar
    if (PrimaryButton("Execute", ImVec2(104, 30))) {
        std::string src = g_text_editor.GetText();
        if (!src.empty()) ExecuteFromHost(src, g_active_script);
    }
    ImGui::SameLine();
    if (ImGui::Button("Save", ImVec2(84, 30))) SaveActiveScript();
    ImGui::SameLine();
    if (ImGui::Button("New", ImVec2(70, 30))) {
        g_text_editor.SetText("-- new script\n");
        g_active_script = "script.lua";
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f);
    ImGui::InputText("##scriptname", &g_active_script);
    ImGui::SameLine();
    if (g_text_editor.IsTextChanged()) {
        ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.16f, 1.0f), "unsaved changes");
    } else {
        ImGui::TextDisabled("saved");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Ctrl+S save  |  Ctrl+Enter execute  |  %s",
                        ScriptsDir().string().c_str());

    ImGui::Spacing();
    if (g_font_mono) ImGui::PushFont(g_font_mono);
    g_text_editor.Render("##source", ImVec2(-1, 0));
    if (g_font_mono) ImGui::PopFont();
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) {
        if (ImGui::IsKeyDown(ImGuiMod_Ctrl) && ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            std::string src = g_text_editor.GetText();
            if (!src.empty()) ExecuteFromHost(src, g_active_script);
        }
        if (ImGui::IsKeyDown(ImGuiMod_Ctrl) && ImGui::IsKeyPressed(ImGuiKey_S)) {
            SaveActiveScript();
        }
    }
}

void RenderScriptsTab() {
    float left_w = 286.0f;
    ImGui::BeginChild("scriptlist", ImVec2(left_w, 0), true);
    ImGui::TextDisabled("scripts/");
    ImGui::Separator();
    static int selected = -1;
    if (ImGui::BeginListBox("##scripts", ImVec2(-1, -1))) {
        for (int i = 0; i < static_cast<int>(g_scripts.size()); ++i) {
            const bool is_sel = (i == selected);
            if (ImGui::Selectable(g_scripts[i].c_str(), is_sel)) selected = i;
            if (is_sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndListBox();
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginGroup();
    if (ImGui::Button("Refresh")) RefreshScripts();
    ImGui::SameLine();
    if (ImGui::Button("Open folder")) {
        ShellExecuteW(nullptr, L"open", ScriptsDir().c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
    }
    ImGui::Spacing();

    if (selected >= 0 && selected < static_cast<int>(g_scripts.size())) {
        const std::string& name = g_scripts[selected];
        ImGui::Text("Selected: %s", name.c_str());
        if (ImGui::Button("Load into editor")) {
            auto content = ReadScriptFile(name);
            if (content) {
                g_text_editor.SetText(*content);
                g_active_script = name;
                Console::Info("Loaded scripts/" + name);
            } else {
                Console::Error("Could not read scripts/" + name);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Execute")) {
            auto content = ReadScriptFile(name);
            if (content) ExecuteFromHost(*content, name);
        }
        ImGui::Spacing();
        if (ImGui::SmallButton("Delete")) {
            std::error_code ec;
            fs::remove(ScriptsDir() / name, ec);
            if (!ec) {
                Console::Info("Deleted scripts/" + name);
                RefreshScripts();
                selected = -1;
            }
        }
    } else {
        ImGui::TextDisabled("select a script on the left");
    }

    ImGui::Spacing();
    ImGui::Separator();
    static char new_name[128] = "";
    ImGui::InputText("##newscript", new_name, sizeof(new_name));
    ImGui::SameLine();
    if (ImGui::Button("Create")) {
        std::string n = new_name;
        if (n.empty()) {
            ImGui::TextColored(ImVec4(0.87f, 0.32f, 0.28f, 1.0f), "enter a name");
        } else {
            if (n.find(".lua") == std::string::npos) n += ".lua";
            if (WriteScriptFile(n, "-- new script\n")) {
                Console::Info("Created scripts/" + n);
                RefreshScripts();
                g_text_editor.SetText("-- new script\n");
                g_active_script = n;
                new_name[0] = '\0';
            }
        }
    }
    ImGui::EndGroup();
}

void RenderConsoleTab() {
    if (ImGui::Button("Clear")) Console::Clear();
    ImGui::SameLine();
    if (ImGui::Button("Copy all")) ImGui::SetClipboardText(Console::Snapshot().c_str());
    ImGui::SameLine();
    ImGui::Checkbox("Auto-scroll", &g_autoscroll);

    ImGui::BeginChild("log", ImVec2(0, 0), true);
    if (g_font_mono) ImGui::PushFont(g_font_mono);
    std::string snap = Console::Snapshot();
    // Colorize per line.
    size_t start = 0;
    while (start < snap.size()) {
        size_t nl = snap.find('\n', start);
        std::string line = snap.substr(start, (nl == std::string::npos ? snap.size() : nl) - start);
        ImGui::TextColored(TagColor(line), "%s", line.c_str());
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (g_autoscroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4)
        ImGui::SetScrollHereY(1.0f);
    if (g_font_mono) ImGui::PopFont();
    ImGui::EndChild();
}

void RenderOffsetsTab() {
    // ---- Offset profiles on disk (works with or without injection) ----
    // Shows every bundled + user dump and marks the one that matches the
    // running build. New dumps dropped into %APPDATA%\RobRush\offsets_profiles
    // are picked up by "Rescan" without restarting anything.
    OffsetProfiles::LoadProfiles();  // idempotent
    auto profiles = OffsetProfiles::ListProfiles();
    std::string running = OffsetProfiles::RunningVersionHash();

    if (profiles.empty()) {
        ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.16f, 1.0f),
                           "No offset profiles found on disk");
        ImGui::TextWrapped("Drop an rbxoffsets dump (version-*.txt) into "
                           "%%APPDATA%%\\RobRush\\offsets_profiles and press "
                           "Rescan — no rebuild needed.");
    } else {
        float rows = static_cast<float>(std::min<size_t>(profiles.size(), 6));
        ImGui::BeginChild("profiles",
                          ImVec2(0, rows * ImGui::GetTextLineHeightWithSpacing() + 16.0f),
                          true);
        for (const auto& p : profiles) {
            if (p.active) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.20f, 0.47f, 0.94f, 1.0f));
                ImGui::TextUnformatted("\xE2\x97\x8F");  // U+25CF — in our glyph range
                ImGui::PopStyleColor();
            } else {
                ImGui::TextDisabled("\xE2\x97\x8B");  // U+25CB — in our glyph range
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(p.version.c_str());
            ImGui::SameLine(0, 14);
            ImGui::TextDisabled("%zu offsets", p.entries);
            ImGui::SameLine(0, 14);
            if (p.bundled) ImGui::TextDisabled("bundled");
            else {
                ImGui::TextColored(ImVec4(0.20f, 0.72f, 0.45f, 1.0f), "user");
            }
            if (p.active) {
                ImGui::SameLine(0, 14);
                ImGui::TextColored(ImVec4(0.20f, 0.47f, 0.94f, 1.0f), "ACTIVE");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", p.source.c_str());
            }
        }
        ImGui::EndChild();
        if (ImGui::Button("Rescan")) {
            OffsetProfiles::Invalidate();
            OffsetProfiles::LoadProfiles();
        }
        ImGui::SameLine();
        if (!running.empty())
            ImGui::TextDisabled("running build: %s", running.c_str());
        else
            ImGui::TextDisabled("running build: unknown (inject first)");
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // ---- Live calibration report from the injected core ----
    bool connected = IPC::IsConnected();
    if (!connected) {
        ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.16f, 1.0f),
                           "Core not attached — inject RobRush.dll first");
        ImGui::TextWrapped("The offsets report is produced by the core after it "
                           "pattern-scans the running Roblox build. It shows "
                           "every entry as FOUND (RVA) or UNKNOWN (needs a new "
                           "pattern; see docs/OFFSETS.md for the recipe).");
        return;
    }

    if (ImGui::Button("Request fresh report")) {
        IPC::SendToDll(IPC::Msg::kReqOffsets);
    }

    std::string report;
    {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        report = g_offsets_report;
    }
    if (report.empty()) {
        ImGui::TextDisabled("waiting for the core report...");
        return;
    }

    ImGui::BeginChild("offsets", ImVec2(0, 0), true);
    size_t start = 0;
    while (start < report.size()) {
        size_t nl = report.find('\n', start);
        std::string line = report.substr(start, (nl == std::string::npos ? report.size() : nl) - start);
        if (line.find("UNKNOWN") != std::string::npos)
            ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.16f, 1.0f), "%s", line.c_str());
        else if (line.rfind("FOUND", 0) == 0)
            ImGui::TextColored(ImVec4(0.20f, 0.72f, 0.45f, 1.0f), "%s", line.c_str());
        else
            ImGui::TextColored(ImVec4(0.42f, 0.46f, 0.53f, 1.0f), "%s", line.c_str());
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    ImGui::EndChild();
}

void RenderSettingsTab() {
    auto& cfg = Config::Get();

    if (ImGui::CollapsingHeader("Overlay", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::SetNextItemWidth(120);
        ImGui::InputInt("Overlay hotkey (virtual-key code)", &cfg.overlay_hotkey);
        ImGui::SameLine();
        ImGui::TextDisabled("(INSERT=45 HOME=36 END=35 PGUP=33 PGDN=34 F5=116)");
        static const int kHotkeys[] = {45, 36, 35, 33, 34, 116, 117, 118};
        static const char* kNames[]  = {"INSERT", "HOME", "END", "PGUP", "PGDN", "F5", "F6", "F7"};
        for (int i = 0; i < 8; ++i) {
            if (i) ImGui::SameLine();
            if (ImGui::SmallButton(kNames[i])) cfg.overlay_hotkey = kHotkeys[i];
        }
        ImGui::SliderInt("Editor font size", &cfg.editor_font_size, 10, 24);
    }
    if (ImGui::CollapsingHeader("Behavior", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Checkbox("Auto-execute on attach (core)", &cfg.auto_execute_on_attach);
        ImGui::Checkbox("Editor autosave", &cfg.editor_autosave);
        ImGui::Checkbox("Core console window", &cfg.enable_console);
        ImGui::SliderInt("HTTP timeout (ms)", &cfg.http_timeout_ms, 1000, 60000);
        ImGui::InputText("Scripts folder (inside workspace)", &cfg.scripts_folder);
    }
    if (ImGui::CollapsingHeader("Appearance")) {
        ImGui::BeginDisabled();
        char theme_buf[32];
        snprintf(theme_buf, sizeof(theme_buf), "%s", cfg.theme.c_str());
        ImGui::InputText("Theme", theme_buf, sizeof(theme_buf));
        ImGui::EndDisabled();
        ImGui::TextDisabled("dark is the only theme in this release");
    }

    ImGui::Spacing();
    if (PrimaryButton("Save settings", ImVec2(150, 30))) {
        Config::Save();
        Console::Info("Settings saved to %APPDATA%\\RobRush\\config.ini");
        Console::Info("Hotkey/folder changes apply on the next injection");
    }
    ImGui::SameLine();
    if (ImGui::Button("Open workspace folder", ImVec2(190, 30))) {
        ShellExecuteW(nullptr, L"open", WorkspaceDir().c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("RobRush v" ROBRUSH_VERSION " — Roblox Luau executor "
                        "(educational project; use responsibly)");
}

}  // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

// Persistent run log — the post-mortem record when something "just doesn't
// work" (injection failures, pattern breaks). Written even when the in-app
// console is closed. Mutex-guarded: host + IPC threads log concurrently.
std::ofstream g_log_file;
std::mutex g_log_file_mu;
void FileLogSink(const std::string& tag, const std::string& line) {
    if (!g_log_file.is_open()) return;
    std::lock_guard<std::mutex> lock(g_log_file_mu);
    g_log_file << (tag.empty() ? "[ ] " : tag + " ") << line << '\n';
    g_log_file.flush();
}

// Last-resort crash record: an unhandled exception in ANY thread lands here,
// so a "the EXE just closes" report still leaves evidence in log.txt.
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    if (g_log_file.is_open()) {
        std::lock_guard<std::mutex> lock(g_log_file_mu);
        g_log_file << "[-] CRASH: unhandled exception 0x" << std::hex
                   << (info && info->ExceptionRecord
                           ? info->ExceptionRecord->ExceptionCode
                           : 0)
                   << std::dec << " — please report this line\n";
        g_log_file.flush();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

template <typename Mutex>
class ConsoleSpdlogSink : public spdlog::sinks::base_sink<Mutex> {protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        std::string text(msg.payload.data(), msg.payload.size());
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        if (msg.level >= spdlog::level::err) Console::Error(text);
        else if (msg.level >= spdlog::level::warn) Console::Warn(text);
        else Console::Info(text);
    }
    void flush_() override {}
};

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDPIAware();
    SetUnhandledExceptionFilter(CrashFilter);

    Config::Load();
    g_admin = IsAdmin();
    SeedBundledOffsetProfiles();
    RefreshScripts();

    // Persistent file log (always on — the only record when enable_console=0).
    {
        wchar_t* appdata = nullptr;
        size_t len = 0;
        _wdupenv_s(&appdata, &len, L"APPDATA");
        fs::path log_dir = appdata ? fs::path(appdata) / L"RobRush"
                                   : fs::temp_directory_path() / "RobRush";
        if (appdata) free(appdata);
        std::error_code ec;
        fs::create_directories(log_dir, ec);
        g_log_file.open(log_dir / L"log.txt", std::ios::trunc);
        Console::SetSink(FileLogSink);
    }

    // Route injector internals (spdlog) into the GUI console.
    spdlog::set_level(spdlog::level::info);
    spdlog::default_logger()->sinks().clear();
    spdlog::default_logger()->sinks().push_back(
        std::make_shared<ConsoleSpdlogSink<std::mutex>>());

    IPC::SetHandler(HandleIpc);
    IPC::StartServer();
    Console::Info("RobRush host ready (pipe " +
                  std::string("\\\\.\\pipe\\RobRushIPC") + ")");

    // Window/taskbar icon from the embedded resource (id 1).
    HICON hAppIcon = reinterpret_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
                      hInstance, hAppIcon, nullptr, nullptr,
                      nullptr, L"RobRushHost", hAppIcon};
    RegisterClassExW(&wc);

    int win_w = 980, win_h = 620;
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + ((work.right - work.left) - win_w) / 2;
    int y = work.top + ((work.bottom - work.top) - win_h) / 2;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"RobRush",
                             WS_OVERLAPPEDWINDOW, x, y, win_w, win_h, nullptr,
                             nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) {
        MessageBoxW(nullptr, L"Failed to create the main window.",
                    L"RobRush", MB_OK | MB_ICONERROR);
        return 1;
    }

    EnableGlassWindow(g_hwnd);  // dark titlebar

    if (!CreateDeviceD3D(g_hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        MessageBoxW(nullptr,
                    L"Direct3D 11 initialization failed.\n"
                    L"Update your graphics driver, or check the log at\n"
                    L"%APPDATA%\\RobRush\\log.txt for details.",
                    L"RobRush", MB_OK | MB_ICONERROR);
        return 1;
    }

    ShowWindow(g_hwnd, nCmdShow ? nCmdShow : SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    // Segoe UI body + semibold title — dramatically better than the default
    // bitmap font. Falls back to the built-in font if the TTFs are missing.
    {
        static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2013, 0x2026,
                                         0x25A0, 0x25CF, 0};
        wchar_t windir[MAX_PATH];
        GetWindowsDirectoryW(windir, MAX_PATH);
        fs::path fonts = fs::path(windir) / "Fonts";
        ImFont* body = io.Fonts->AddFontFromFileTTF(
            (fonts / "segoeui.ttf").string().c_str(), 16.0f, nullptr, ranges);
        if (!body) body = io.Fonts->AddFontDefault();
        g_font_title = io.Fonts->AddFontFromFileTTF(
            (fonts / "seguisb.ttf").string().c_str(), 24.0f, nullptr, ranges);
        g_font_mono = io.Fonts->AddFontFromFileTTF(
            (fonts / "consola.ttf").string().c_str(), 14.0f, nullptr, ranges);
        if (!g_font_title) g_font_title = body;
        if (!g_font_mono) g_font_mono = body;
        if (body) io.FontDefault = body;
    }

    ApplyAppTheme();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // Lua editor: language definition + starter script.
    g_text_editor.SetLanguageDefinition(TextEditor::LanguageDefinition::Lua());
    g_text_editor.SetText(
        "-- RobRush — Luau script editor\n"
        "-- Execute: button or Ctrl+Enter   Save: button or Ctrl+S\n"
        "-- Scripts live in %APPDATA%\\RobRush\\workspace\\scripts\n\n"
        "print(\"hello from RobRush!\")\n");

    auto last_frame = std::chrono::steady_clock::now();

    MSG msg = {};
    while (g_running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_running = false;
        }
        if (!g_running) break;

        try {  // an escaping throw would std::terminate the GUI — stop here instead
        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_frame).count();
        last_frame = now;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Glass backdrop: soft glow blobs painted inside the opaque window.
        {
            ImDrawList* bg = ImGui::GetBackgroundDrawList();
            ImVec2 vp = ImGui::GetMainViewport()->Size;
            GlowBlob(bg, ImVec2(vp.x * 0.85f, vp.y * 0.06f), 430.0f,
                     ImVec4(0.20f, 0.47f, 0.94f, 0.17f), 8);
            GlowBlob(bg, ImVec2(vp.x * 0.08f, vp.y * 0.94f), 400.0f,
                     ImVec4(0.10f, 0.65f, 0.90f, 0.13f), 8);
            GlowBlob(bg, ImVec2(vp.x * 0.48f, vp.y * 0.40f), 260.0f,
                     ImVec4(0.55f, 0.25f, 0.90f, 0.07f), 7);
        }

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
        ImGui::Begin("##main", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar();

        // Header: brand + version + connection pill
        {
            ImVec2 header_pos = ImGui::GetCursorScreenPos();
            ImDrawList* dl = ImGui::GetWindowDrawList();

            float title_h = ImGui::GetTextLineHeight();
            if (g_font_title) ImGui::PushFont(g_font_title);
            title_h = ImGui::GetTextLineHeight();
            ImGui::TextUnformatted("RobRush");
            if (g_font_title) ImGui::PopFont();
            float header_h = title_h + 12.0f;

            ImGui::SameLine();
            ImGui::SetCursorPosY(header_pos.y + (title_h - ImGui::GetTextLineHeight()) * 0.6f);
            ImGui::TextDisabled("v" ROBRUSH_VERSION);

            // Right-aligned status pill, vertically centered on the title.
            bool conn = IPC::IsConnected();
            float pill_w = 148.0f;
            float pill_h = ImGui::GetTextLineHeight() + 10.0f;
            float pill_y = header_pos.y + (title_h - pill_h) * 0.5f + 2.0f;
            ImVec2 a(ImGui::GetWindowWidth() - pill_w - 14.0f, pill_y);
            ImVec2 b(a.x + pill_w, a.y + pill_h);
            ImU32 fill = ImGui::ColorConvertFloat4ToU32(
                conn ? ImVec4(0.20f, 0.72f, 0.45f, 0.16f) : ImVec4(1, 1, 1, 0.06f));
            ImU32 dot = ImGui::ColorConvertFloat4ToU32(
                conn ? ImVec4(0.20f, 0.72f, 0.45f, 1.0f) : ImVec4(0.50f, 0.53f, 0.60f, 1.0f));
            ImU32 edge = ImGui::ColorConvertFloat4ToU32(ImVec4(1, 1, 1, 0.12f));
            dl->AddRectFilled(a, b, fill, 12.0f);
            dl->AddRect(a, b, edge, 12.0f);
            dl->AddCircleFilled(ImVec2(a.x + 16.0f, (a.y + b.y) * 0.5f), 4.0f, dot, 16);
            ImGui::SetCursorScreenPos(ImVec2(a.x + 28.0f, a.y + 5.0f));
            ImGui::TextUnformatted(conn ? "CORE ATTACHED" : "CORE OFFLINE");
            ImGui::SetCursorScreenPos(ImVec2(header_pos.x, header_pos.y + header_h));
        }

        // SaaS layout: left rail + content card area
        const float rail_w = 186.0f;
        ImGui::BeginChild("##rail", ImVec2(rail_w, 0), false,
                          ImGuiWindowFlags_NoScrollbar);
        RenderRail(rail_w - 16.0f);
        ImGui::EndChild();

        ImGui::SameLine(0.0f, 8.0f);
        ImGui::BeginChild("##content", ImVec2(0, 0), true,
                          ImGuiWindowFlags_NoScrollbar);
        switch (g_page) {
            case Page::Injector: RenderInjectorTab(dt); break;
            case Page::Editor:   RenderEditorTab();   break;
            case Page::Scripts:  RenderScriptsTab();  break;
            case Page::Console:  RenderConsoleTab();  break;
            case Page::Offsets:  RenderOffsetsTab();  break;
            case Page::Settings: RenderSettingsTab(); break;
        }
        ImGui::EndChild();

        ImGui::End();

        // Rendering
        ImGui::Render();
        const float clear_color[4] = {0.055f, 0.063f, 0.075f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView,
                                                   clear_color);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);  // vsync — GUI app, keep it calm
        } catch (...) {
            Console::Error("Unhandled error in the render loop — stopping");
            break;
        }
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
