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

#include <d3d11.h>
#include <dxgi.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_stdlib.h>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/base_sink.h>

#include "core/console.hpp"
#include "injector/injector.hpp"
#include "injector/process.hpp"
#include "ipc/protocol.hpp"
#include "ipc/server.hpp"
#include "utils/config.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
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

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (g_pd3dDevice && wParam != SIZE_MINIMIZED) {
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
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL feature_level;
    const D3D_FEATURE_LEVEL levels[1] = {D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1,
        D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &feature_level,
        &g_pd3dDeviceContext);
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget() {
    ID3D11Texture2D* back_buffer = nullptr;
    g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                            reinterpret_cast<LPVOID*>(&back_buffer));
    if (back_buffer) {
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

// ---------------------------------------------------------------------------
// App state shared with IPC threads
// ---------------------------------------------------------------------------

std::mutex g_ipc_mu;
std::string g_core_status = "Core not attached";
std::string g_offsets_report;

std::atomic<bool> g_injecting{false};
DWORD g_injected_pid = 0;
bool g_admin = false;

std::string g_editor;
std::string g_active_script = "script.lua";
std::vector<std::string> g_scripts;
bool g_autoscroll = true;
bool g_auto_inject = false;

constexpr const wchar_t* kTargetProcess = L"RobloxPlayerBeta.exe";

void HandleIpc(const std::string& msg) {
    std::string cmd, rest;
    IPC::SplitCommand(msg, cmd, rest);

    if (cmd == IPC::Msg::kHello) {
        Console::Info("Core attached (RobRush.dll v" + rest + ")");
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
// Theme — dark, flat, rounded
// ---------------------------------------------------------------------------

void ApplyAppTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.FrameRounding = 6.0f;
    s.GrabRounding = 5.0f;
    s.ScrollbarRounding = 8.0f;
    s.TabRounding = 6.0f;
    s.PopupRounding = 6.0f;
    s.ChildRounding = 8.0f;
    s.FramePadding = ImVec2(10, 6);
    s.ItemSpacing = ImVec2(10, 8);
    s.WindowPadding = ImVec2(14, 12);
    s.WindowBorderSize = 0.0f;
    s.FrameBorderSize = 0.0f;
    s.ScrollbarSize = 14.0f;
    s.GrabMinSize = 10.0f;

    const ImVec4 bg(0.055f, 0.063f, 0.075f, 1.0f);        // #0E1013
    const ImVec4 panel(0.086f, 0.094f, 0.110f, 1.0f);     // #161820
    const ImVec4 child(0.090f, 0.098f, 0.114f, 1.0f);
    const ImVec4 border(0.14f, 0.16f, 0.19f, 1.0f);
    const ImVec4 text(0.84f, 0.86f, 0.89f, 1.0f);
    const ImVec4 dim(0.42f, 0.46f, 0.53f, 1.0f);
    const ImVec4 accent(0.42f, 0.36f, 0.91f, 1.0f);       // violet
    const ImVec4 accentHi(0.49f, 0.42f, 0.92f, 1.0f);
    const ImVec4 accentLo(0.35f, 0.29f, 0.82f, 1.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                 = text;
    c[ImGuiCol_TextDisabled]         = dim;
    c[ImGuiCol_WindowBg]             = bg;
    c[ImGuiCol_ChildBg]              = child;
    c[ImGuiCol_PopupBg]              = panel;
    c[ImGuiCol_Border]               = border;
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]              = panel;
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.11f, 0.12f, 0.14f, 1.0f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.13f, 0.14f, 0.17f, 1.0f);
    c[ImGuiCol_TitleBg]              = bg;
    c[ImGuiCol_TitleBgActive]        = bg;
    c[ImGuiCol_MenuBarBg]            = panel;
    c[ImGuiCol_ScrollbarBg]          = bg;
    c[ImGuiCol_ScrollbarGrab]        = border;
    c[ImGuiCol_ScrollbarGrabHovered] = dim;
    c[ImGuiCol_ScrollbarGrabActive]  = accent;
    c[ImGuiCol_CheckMark]            = accent;
    c[ImGuiCol_SliderGrab]           = accent;
    c[ImGuiCol_SliderGrabActive]     = accentHi;
    c[ImGuiCol_Button]               = panel;
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.12f, 0.13f, 0.16f, 1.0f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.15f, 0.16f, 0.20f, 1.0f);
    c[ImGuiCol_Header]               = panel;
    c[ImGuiCol_HeaderHovered]        = accentLo;
    c[ImGuiCol_HeaderActive]         = accent;
    c[ImGuiCol_Separator]            = border;
    c[ImGuiCol_SeparatorHovered]     = accent;
    c[ImGuiCol_SeparatorActive]      = accent;
    c[ImGuiCol_ResizeGrip]           = border;
    c[ImGuiCol_ResizeGripHovered]    = accent;
    c[ImGuiCol_ResizeGripActive]     = accent;
    c[ImGuiCol_Tab]                  = bg;
    c[ImGuiCol_TabHovered]           = accent;
    c[ImGuiCol_PlotLines]            = accent;
    c[ImGuiCol_PlotHistogram]        = accent;
    c[ImGuiCol_TableHeaderBg]        = panel;
    c[ImGuiCol_TableRowBg]           = bg;
    c[ImGuiCol_TableRowBgAlt]        = child;
    c[ImGuiCol_TextSelectedBg]       = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_DragDropTarget]       = accent;
}

// Backwards-compatible alias for older ImGui headers (TabSelected vs TabActive).
// (Kept minimal: if the column names change, only this theme function moves.)

// ---------------------------------------------------------------------------
// Tabs
// ---------------------------------------------------------------------------

ImVec4 TagColor(const std::string& line) {
    if (line.rfind("[+]", 0) == 0) return ImVec4(0.20f, 0.72f, 0.45f, 1.0f);
    if (line.rfind("[!]", 0) == 0) return ImVec4(0.90f, 0.62f, 0.16f, 1.0f);
    if (line.rfind("[-]", 0) == 0) return ImVec4(0.87f, 0.32f, 0.28f, 1.0f);
    return ImVec4(0.84f, 0.86f, 0.89f, 1.0f);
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
    ImGui::BeginChild("cards", ImVec2(0, 118), true);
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
    if (ImGui::Button("Inject RobRush.dll", ImVec2(220, 40))) {
        DWORD pid = cached_pid;
        std::thread(DoInject, pid).detach();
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
        DWORD pid = cached_pid;
        std::thread(DoInject, pid).detach();
    }
ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.42f, 0.46f, 0.53f, 1.0f));
    ImGui::TextWrapped(
        "Injection manual-maps the core into the Roblox process (direct syscalls, "
        "no LoadLibrary). Use the overlay hotkey inside the game, or execute "
        "scripts from the Editor tab of this window.");
    ImGui::PopStyleColor();
}

void RenderEditorTab() {
    // Toolbar
    if (ImGui::Button("Execute", ImVec2(110, 32))) {
        if (!g_editor.empty()) ExecuteFromHost(g_editor, g_active_script);
    }
    ImGui::SameLine();
    if (ImGui::Button("Save", ImVec2(90, 32))) {
        if (WriteScriptFile(g_active_script, g_editor)) {
            Console::Info("Saved scripts/" + g_active_script);
            RefreshScripts();
        } else {
            Console::Error("Save failed for scripts/" + g_active_script);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("New", ImVec2(90, 32))) {
        g_editor.clear();
        g_active_script = "script.lua";
    }
    ImGui::SameLine();
    if (ImGui::Button("Clear editor", ImVec2(110, 32))) g_editor.clear();

    ImGui::SameLine();
    float name_w = 260.0f;
    ImGui::SetNextItemWidth(name_w);
    ImGui::InputText("##scriptname", &g_active_script);
    ImGui::SameLine();
    ImGui::TextDisabled("%d chars", static_cast<int>(g_editor.size()));

    ImGui::Spacing();
    ImGui::InputTextMultiline("##source", &g_editor,
                              ImVec2(-1, -ImGui::GetFrameHeightWithSpacing() - 6),
                              ImGuiInputTextFlags_AllowTabInput);
    ImGui::TextDisabled("Ctrl+Enter executes — scripts live in %s",
                        ScriptsDir().string().c_str());

    // Ctrl+Enter shortcut
    if (ImGui::IsKeyDown(ImGuiMod_Ctrl) && ImGui::IsKeyPressed(ImGuiKey_Enter) &&
        !g_editor.empty()) {
        ExecuteFromHost(g_editor, g_active_script);
    }
}

void RenderScriptsTab() {
    float left_w = 320.0f;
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
                g_editor = *content;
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
                g_editor = "-- new script\n";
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
    ImGui::EndChild();
}

void RenderOffsetsTab() {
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
    if (ImGui::Button("Save settings", ImVec2(160, 32))) {
        Config::Save();
        Console::Info("Settings saved to %APPDATA%\\RobRush\\config.ini");
        Console::Info("Hotkey/folder changes apply on the next injection");
    }
    ImGui::SameLine();
    if (ImGui::Button("Open workspace folder", ImVec2(200, 32))) {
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

template <typename Mutex>
class ConsoleSpdlogSink : public spdlog::sinks::base_sink<Mutex> {
protected:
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

    Config::Load();
    g_admin = IsAdmin();
    RefreshScripts();

    // Route injector internals (spdlog) into the GUI console.
    spdlog::set_level(spdlog::level::info);
    spdlog::default_logger()->sinks().clear();
    spdlog::default_logger()->sinks().push_back(
        std::make_shared<ConsoleSpdlogSink<std::mutex>>());

    IPC::SetHandler(HandleIpc);
    IPC::StartServer();
    Console::Info("RobRush host ready (pipe " +
                  std::string("\\\\.\\pipe\\RobRushIPC") + ")");

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
                      hInstance, nullptr, nullptr, nullptr,
                      nullptr, L"RobRushHost", nullptr};
    RegisterClassExW(&wc);

    int win_w = 1180, win_h = 740;
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + ((work.right - work.left) - win_w) / 2;
    int y = work.top + ((work.bottom - work.top) - win_h) / 2;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"RobRush",
                             WS_OVERLAPPEDWINDOW, x, y, win_w, win_h, nullptr,
                             nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return 1;

    if (!CreateDeviceD3D(g_hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ShowWindow(g_hwnd, nCmdShow ? nCmdShow : SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    ApplyAppTheme();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    auto last_frame = std::chrono::steady_clock::now();

    MSG msg = {};
    while (g_running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_running = false;
        }
        if (!g_running) break;

        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_frame).count();
        last_frame = now;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 12));
        ImGui::Begin("##main", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar();

        // Header
        ImGui::Text("RobRush");
        ImGui::SameLine();
        ImGui::TextDisabled("v" ROBRUSH_VERSION);
        ImGui::SameLine(ImGui::GetWindowWidth() - 220.0f);
        if (IPC::IsConnected()) {
            ImGui::TextColored(ImVec4(0.20f, 0.72f, 0.45f, 1.0f), "CORE ATTACHED");
        } else {
            ImGui::TextColored(ImVec4(0.42f, 0.46f, 0.53f, 1.0f), "CORE OFFLINE");
        }
        ImGui::Separator();

        if (ImGui::BeginTabBar("main_tabs", ImGuiTabBarFlags_None)) {
            float dt_poll = dt;
            if (ImGui::BeginTabItem("Injector")) { RenderInjectorTab(dt_poll); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Editor"))   { RenderEditorTab();   ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Scripts"))  { RenderScriptsTab();  ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Console"))  { RenderConsoleTab();  ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Offsets"))  { RenderOffsetsTab();  ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Settings")) { RenderSettingsTab(); ImGui::EndTabItem(); }
            ImGui::EndTabBar();
        }

        ImGui::End();

        // Rendering
        ImGui::Render();
        const float clear_color[4] = {0.055f, 0.063f, 0.075f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView,
                                                   clear_color);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);  // vsync — GUI app, keep it calm
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
