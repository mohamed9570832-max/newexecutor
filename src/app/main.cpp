// ExoGen.exe — desktop GUI host process.
//
// Rendered with Nuklear (immediate-mode GUI, single header) on the Win32/GDI
// backend. The window has a tab bar with six pages:
//   Injector — attach to Roblox and manual-map ExoGen.dll
//   Editor   — write Luau, execute it inside the injected core over IPC
//   Scripts  — browse the workspace scripts folder
//   Console  — unified log: host output + mirrored core output
//   Offsets  — live calibration report from the running build
//   Settings — config.ini editor (hotkey, timeouts, folders...)
//
// The DLL inside Roblox connects back over \\.\pipe\ExoGenIPC (see src/ipc/).
// While the EXE runs it is the pipe server; the DLL mirrors its console,
// reports offsets and executes scripts sent from this UI.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <shellapi.h>
#include <dwmapi.h>

#include "thirdparty/nuklear/nuklear.h"
#include "thirdparty/nuklear/nuklear_gdi.h"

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

#ifndef EXOGEN_VERSION
#define EXOGEN_VERSION "1.0.0"
#endif

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Nuklear / GUI state
// ---------------------------------------------------------------------------

namespace {

struct nk_context* g_ctx = nullptr;
GdiFont* g_font_body = nullptr;
GdiFont* g_font_mono = nullptr;
GdiFont* g_font_cur = nullptr;  // active font (switched for mono panes)
HWND g_hwnd = nullptr;
bool g_running = true;

// Shared app state (also touched by IPC threads).
std::mutex g_ipc_mu;
std::string g_core_status = "Core not attached";
std::string g_offsets_report;

std::atomic<bool> g_injecting{false};
DWORD g_injected_pid = 0;
bool g_admin = false;

std::string g_editor;           // kept in sync for scripts-tab handoff
std::string g_active_script = "script.lua";
std::vector<std::string> g_scripts;
bool g_autoscroll = true;
bool g_auto_inject = false;

// Nuklear edit buffers (must be contiguous, NUL-terminated, fixed max size).
static char g_editor_buf[1 << 20];   // 1 MiB editor
static int g_editor_len = 0;
static char g_script_name_buf[256] = "script.lua";

enum class Page { Injector, Editor, Scripts, Console, Offsets, Settings };
Page g_page = Page::Injector;

constexpr const wchar_t* kTargetProcess = L"RobloxPlayerBeta.exe";

// Dark theme helpers.
nk_color Nk(unsigned r, unsigned g, unsigned b, unsigned a = 255) {
    return nk_color{static_cast<nk_byte>(r), static_cast<nk_byte>(g),
                    static_cast<nk_byte>(b), static_cast<nk_byte>(a)};
}

void ApplyDarkTheme() {
    struct nk_style* s = &g_ctx->style;
    const nk_color bg        = Nk(14, 16, 22);
    const nk_color text      = Nk(224, 227, 233);
    const nk_color dim       = Nk(130, 135, 148);
    const nk_color accent    = Nk(51, 120, 240);
    const nk_color accent_hi = Nk(72, 143, 255);
    const nk_color panel     = Nk(26, 30, 38);
    const nk_color line      = Nk(48, 54, 66);

    // Nuklear v4 stores colors in a per-widget style, not a flat array.
    // nk_style_from_table applies a color table to every widget style at once.
    nk_color table[NK_COLOR_COUNT] = {};
    table[NK_COLOR_TEXT]                 = text;
    table[NK_COLOR_WINDOW]               = bg;
    table[NK_COLOR_HEADER]               = Nk(22, 26, 34);
    table[NK_COLOR_BORDER]               = line;
    table[NK_COLOR_BUTTON]               = panel;
    table[NK_COLOR_BUTTON_HOVER]         = Nk(38, 44, 56);
    table[NK_COLOR_BUTTON_ACTIVE]        = Nk(48, 54, 66);
    table[NK_COLOR_TOGGLE]               = panel;
    table[NK_COLOR_TOGGLE_HOVER]         = Nk(38, 44, 56);
    table[NK_COLOR_TOGGLE_CURSOR]        = accent;
    table[NK_COLOR_SELECT]               = Nk(30, 34, 42);
    table[NK_COLOR_SELECT_ACTIVE]        = Nk(51, 120, 240, 70);
    table[NK_COLOR_SLIDER]               = Nk(20, 24, 32);
    table[NK_COLOR_SLIDER_CURSOR]        = accent;
    table[NK_COLOR_SLIDER_CURSOR_HOVER]  = accent_hi;
    table[NK_COLOR_SLIDER_CURSOR_ACTIVE] = accent_hi;
    table[NK_COLOR_PROPERTY]             = Nk(22, 26, 34);
    table[NK_COLOR_EDIT]                 = Nk(18, 22, 28);
    table[NK_COLOR_EDIT_CURSOR]          = accent_hi;
    table[NK_COLOR_COMBO]                = panel;
    table[NK_COLOR_CHART]                = dim;
    table[NK_COLOR_CHART_COLOR]          = panel;
    table[NK_COLOR_CHART_COLOR_HIGHLIGHT] = Nk(222, 82, 71);
    table[NK_COLOR_SCROLLBAR]            = Nk(0, 0, 0, 0);
    table[NK_COLOR_SCROLLBAR_CURSOR]     = Nk(60, 66, 80);
    table[NK_COLOR_SCROLLBAR_CURSOR_HOVER]     = Nk(80, 88, 104);
    table[NK_COLOR_SCROLLBAR_CURSOR_ACTIVE]     = Nk(100, 108, 126);
    table[NK_COLOR_TAB_HEADER]           = Nk(22, 26, 34);
    table[NK_COLOR_KNOB]                 = panel;
    table[NK_COLOR_KNOB_CURSOR]          = accent;
    table[NK_COLOR_KNOB_CURSOR_HOVER]    = accent_hi;
    table[NK_COLOR_KNOB_CURSOR_ACTIVE]   = accent_hi;
    nk_style_from_table(g_ctx, table);

    // nk_style_from_table resets the style font; restore the body font via the
    // GDI backend helper (struct GdiFont is opaque outside its implementation TU).
    if (g_font_body) nk_gdi_set_font(g_font_body);
    s->window.spacing.x = 8.0f;
    s->window.spacing.y = 6.0f;
    s->window.padding.x = 10.0f;
    s->window.padding.y = 8.0f;
    s->window.group_padding.x = 10.0f;
    s->window.group_padding.y = 8.0f;
    s->window.header.padding.x = 10.0f;
    s->window.header.padding.y = 8.0f;
    s->window.min_size.x = 320.0f;
    s->window.min_size.y = 200.0f;
}

// Switch the active font (used to render mono panes in Consolas).
void UseMonoFont(bool mono) {
    GdiFont* want = mono ? g_font_mono : g_font_body;
    if (g_font_cur == want) return;
    nk_gdi_set_font(want);
    g_font_cur = want;
}

// Forward declarations (defined in the tab-rendering section below).
void SaveActiveScript();
void ExecuteFromHost(const std::string& source, const std::string& name);

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Ctrl+S saves the active script from anywhere in the Editor tab.
    if (msg == WM_KEYDOWN && wParam == 'S' &&
        (GetKeyState(VK_CONTROL) & (1 << 15))) {
        if (g_page == Page::Editor) SaveActiveScript();
        return 1;
    }
    if (g_ctx && nk_gdi_handle_event(hWnd, msg, wParam, lParam)) return 1;
    switch (msg) {
        case WM_DESTROY:
            g_running = false;
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// Dark titlebar only — keeps the window looking consistent on every machine.
void EnableGlassWindow(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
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

fs::path DllPath() { return ExeDir() / L"ExoGen.dll"; }

fs::path WorkspaceDir() {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    fs::path root;
    if (appdata) {
        root = fs::path(appdata) / L"ExoGen";
        free(appdata);
    } else {
        root = fs::temp_directory_path() / "ExoGen";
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

// The injected core runs from a manual-mapped image the Windows loader does
// not know about, so it cannot locate the bundled profiles next to ExoGen.exe.
// Seed them into the per-user profile dir (which the core does search) without
// overwriting any user-dropped dump of the same name.
void SeedBundledOffsetProfiles() {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    fs::path user_dir = appdata ? fs::path(appdata) / L"ExoGen" / L"offsets_profiles"
                                : fs::temp_directory_path() / "ExoGen" / "offsets_profiles";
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
// IPC handler
// ---------------------------------------------------------------------------

void HandleIpc(const std::string& msg) {
    std::string cmd, rest;
    IPC::SplitCommand(msg, cmd, rest);

    if (cmd == IPC::Msg::kHello) {
        Console::Info("Core attached (ExoGen.dll v" + rest + ")");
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
// Tab rendering
// ---------------------------------------------------------------------------

// A compact status line: label left, value right (colored).
void StatusLine(const char* label, const std::string& value,
                const nk_color& value_color) {
    nk_layout_row_dynamic(g_ctx, 0, 2);
    nk_label(g_ctx, label, NK_TEXT_LEFT);
    nk_label_colored(g_ctx, value.c_str(), NK_TEXT_RIGHT, value_color);
}

void RenderInjectorTab() {
    // Poll for the Roblox process periodically.
    static DWORD cached_pid = 0;
    static int poll_accum = 0;
    poll_accum += 1;
    if (poll_accum > 90) {  // ~1.5s at 60fps
        poll_accum = 0;
        cached_pid = Process::FindByName(kTargetProcess);
    }

    bool connected = IPC::IsConnected();
    std::string status;
    {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        status = g_core_status;
    }

    bool dll_ok = fs::exists(DllPath());

    // Status cards
    StatusLine("TARGET", cached_pid
                              ? ("Roblox Player  (pid " + std::to_string(cached_pid) + ")")
                              : "Not running",
               cached_pid ? Nk(51, 184, 115) : Nk(222, 82, 71));
    StatusLine("DLL", dll_ok ? "ExoGen.dll found" : "ExoGen.dll missing",
               dll_ok ? Nk(51, 184, 115) : Nk(222, 82, 71));
    StatusLine("PRIVILEGES", g_admin ? "Administrator — ready"
                                      : "Not elevated — run as admin",
               g_admin ? Nk(51, 184, 115) : Nk(232, 158, 41));
    StatusLine("CORE", connected ? status : "OFFLINE — host pipe open",
               connected ? Nk(51, 184, 115) : Nk(110, 118, 132));

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);

    // Action row
    bool can_inject = cached_pid && dll_ok && !g_injecting.load();
    nk_layout_row_static(g_ctx, 30, 0, 3);
    // Inject button: highlight with a custom styled button when enabled.
    bool inject_pressed = false;
    if (can_inject) {
        struct nk_style_button inj = g_ctx->style.button;
        inj.normal = nk_style_item_color(Nk(51, 120, 240));
        inj.hover = nk_style_item_color(Nk(72, 143, 255));
        inj.active = nk_style_item_color(Nk(40, 96, 200));
        inj.text_background = Nk(51, 120, 240);
        inj.text_normal = Nk(255, 255, 255);
        inj.text_hover = Nk(255, 255, 255);
        inj.text_active = Nk(255, 255, 255);
        inject_pressed = nk_button_text_styled(g_ctx, &inj,
                                               "Inject ExoGen.dll", -1);
    } else {
        inject_pressed = nk_button_text(g_ctx, "Inject ExoGen.dll", -1);
    }
    if (inject_pressed) StartInject(cached_pid);

    { int v = g_auto_inject; nk_checkbox_label(g_ctx, "Auto-inject when Roblox starts", &v); g_auto_inject = v != 0; }
    if (g_injected_pid) {
        nk_label(g_ctx, ("injected into pid " + std::to_string(g_injected_pid)).c_str(),
                 NK_TEXT_LEFT);
    }

    // Auto-inject: fire once per Roblox process, never while a run is active.
    if (g_auto_inject && cached_pid && cached_pid != g_injected_pid &&
        !g_injecting.load() && dll_ok) {
        StartInject(cached_pid);
    }

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_label(g_ctx,
             "Injection manual-maps the core into the Roblox process (direct "
             "syscalls, no LoadLibrary). Use the overlay hotkey inside the "
             "game, or execute scripts from the Editor tab.",
             NK_TEXT_LEFT);
}

void SaveActiveScript() {
    g_editor.assign(g_editor_buf, static_cast<size_t>(g_editor_len));
    if (WriteScriptFile(g_active_script, g_editor)) {
        Console::Info("Saved scripts/" + g_active_script);
        RefreshScripts();
    } else {
        Console::Error("Save failed for scripts/" + g_active_script);
    }
}

void RenderEditorTab() {
    // Ctrl+Enter executes the current buffer.
    if (nk_input_is_key_pressed(&g_ctx->input, NK_KEY_ENTER) &&
        (GetKeyState(VK_CONTROL) & (1 << 15))) {
        g_editor.assign(g_editor_buf, static_cast<size_t>(g_editor_len));
        if (g_editor_len > 0) ExecuteFromHost(g_editor, g_active_script);
    }

    nk_layout_row_static(g_ctx, 30, 0, 5);
    if (nk_button_text(g_ctx, "Execute", -1)) {
        g_editor.assign(g_editor_buf, static_cast<size_t>(g_editor_len));
        if (g_editor_len > 0) ExecuteFromHost(g_editor, g_active_script);
    }
    if (nk_button_text(g_ctx, "Save", -1)) SaveActiveScript();
    if (nk_button_text(g_ctx, "New", -1)) {
        std::snprintf(g_editor_buf, sizeof(g_editor_buf), "-- new script\n");
        g_editor_len = static_cast<int>(std::strlen("-- new script\n"));
        g_editor = "-- new script\n";
        g_active_script = "script.lua";
    }
    if (nk_button_text(g_ctx, "Rescan", -1)) RefreshScripts();

    // Script name field (grows to fill remaining row space).
    nk_layout_row_dynamic(g_ctx, 30, 1);
    int name_len = static_cast<int>(std::strlen(g_script_name_buf));
    nk_edit_string(g_ctx, NK_EDIT_FIELD, g_script_name_buf, &name_len,
                   static_cast<int>(sizeof(g_script_name_buf) - 1), nk_filter_default);
    g_active_script = g_script_name_buf;

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_label(g_ctx, "Ctrl+Enter executes   |   Ctrl+S saves", NK_TEXT_LEFT);
    nk_layout_row_dynamic(g_ctx, 8.0f, 1);

    // Multiline editor in a scrolling group.
    UseMonoFont(true);
    static struct nk_scroll editor_scroll = {};
    if (nk_group_scrolled_begin(g_ctx, &editor_scroll, "Editor",
                                NK_WINDOW_BORDER)) {
        int len = g_editor_len;
        nk_edit_string(g_ctx, NK_EDIT_EDITOR, g_editor_buf, &len,
                       static_cast<int>(sizeof(g_editor_buf) - 1), nk_filter_default);
        g_editor_len = len;
        if (g_editor_len < static_cast<int>(sizeof(g_editor_buf)) - 1)
            g_editor_buf[g_editor_len] = '\0';
        nk_group_scrolled_end(g_ctx);
    } else {
        nk_group_scrolled_end(g_ctx);
    }
    UseMonoFont(false);
}

void RenderScriptsTab() {
    static int selected = -1;

    nk_layout_row_static(g_ctx, 30, 0, 3);
    if (nk_button_text(g_ctx, "Refresh", -1)) RefreshScripts();
    if (nk_button_text(g_ctx, "Open folder", -1)) {
        ShellExecuteW(nullptr, L"open", ScriptsDir().c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
    }

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);

    // Left: script list. Right: actions + new-script.
    nk_layout_row_dynamic(g_ctx, 0, 2);

    // Script list
    if (nk_group_begin(g_ctx, "scripts", NK_WINDOW_BORDER)) {
        nk_layout_row_dynamic(g_ctx, 26, 1);
        for (int i = 0; i < static_cast<int>(g_scripts.size()); ++i) {
            int sel = (i == selected);
            if (nk_selectable_label(g_ctx, g_scripts[i].c_str(),
                                    NK_TEXT_LEFT, &sel)) selected = i;
        }
        nk_group_end(g_ctx);
    }

    // Actions
    if (nk_group_begin(g_ctx, "actions", NK_WINDOW_BORDER)) {
        if (selected >= 0 && selected < static_cast<int>(g_scripts.size())) {
            const std::string& name = g_scripts[selected];
            nk_labelf(g_ctx, NK_TEXT_LEFT, "Selected: %s", name.c_str());
            nk_layout_row_static(g_ctx, 30, 0, 3);
            if (nk_button_text(g_ctx, "Load into editor", -1)) {
                auto content = ReadScriptFile(name);
                if (content) {
                    size_t n = content->size();
                    if (n >= sizeof(g_editor_buf)) n = sizeof(g_editor_buf) - 1;
                    std::memcpy(g_editor_buf, content->data(), n);
                    g_editor_len = static_cast<int>(n);
                    g_editor_buf[g_editor_len] = '\0';
                    g_editor = *content;
                    g_active_script = name;
                    Console::Info("Loaded scripts/" + name);
                    g_page = Page::Editor;
                } else {
                    Console::Error("Could not read scripts/" + name);
                }
            }
            if (nk_button_text(g_ctx, "Execute", -1)) {
                auto content = ReadScriptFile(name);
                if (content) ExecuteFromHost(*content, name);
            }
            if (nk_button_text(g_ctx, "Delete", -1)) {
                std::error_code ec;
                fs::remove(ScriptsDir() / name, ec);
                if (!ec) {
                    Console::Info("Deleted scripts/" + name);
                    RefreshScripts();
                    selected = -1;
                }
            }
        } else {
            nk_label(g_ctx, "select a script on the left", NK_TEXT_LEFT);
        }

        nk_layout_row_dynamic(g_ctx, 8.0f, 1);
        static char new_name[128] = "";
        nk_label(g_ctx, "New script name:", NK_TEXT_LEFT);
        nk_layout_row_dynamic(g_ctx, 30, 1);
        int nn_len = static_cast<int>(std::strlen(new_name));
        nk_edit_string(g_ctx, NK_EDIT_FIELD, new_name, &nn_len,
                       static_cast<int>(sizeof(new_name) - 1), nk_filter_default);
        nk_layout_row_static(g_ctx, 30, 0, 1);
        if (nk_button_text(g_ctx, "Create", -1)) {
            std::string n = new_name;
            if (n.empty()) {
                Console::Warn("enter a name");
            } else {
                if (n.find(".lua") == std::string::npos) n += ".lua";
                if (WriteScriptFile(n, "-- new script\n")) {
                    Console::Info("Created scripts/" + n);
                    RefreshScripts();
                    std::snprintf(g_editor_buf, sizeof(g_editor_buf), "-- new script\n");
                    g_editor_len = static_cast<int>(std::strlen("-- new script\n"));
                    g_editor = "-- new script\n";
                    g_active_script = n;
                    new_name[0] = '\0';
                }
            }
        }
        nk_label(g_ctx, ScriptsDir().string().c_str(), NK_TEXT_LEFT);
    }
    nk_group_end(g_ctx);
}

void RenderConsoleTab() {
    nk_layout_row_static(g_ctx, 30, 0, 3);
    if (nk_button_text(g_ctx, "Clear", -1)) Console::Clear();
    if (nk_button_text(g_ctx, "Copy all", -1)) {
        // Clipboard via the Win32 API (the GDI backend has no clipboard).
        std::string snap = Console::Snapshot();
        if (!snap.empty() && OpenClipboard(g_hwnd)) {
            size_t n = snap.size() + 1;
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
            if (g) {
                std::memcpy(GlobalLock(g), snap.c_str(), n);
                GlobalUnlock(g);
                SetClipboardData(CF_UNICODETEXT, g);
            }
            CloseClipboard();
        }
    }
    { int v = g_autoscroll; nk_checkbox_label(g_ctx, "Auto-scroll", &v); g_autoscroll = v != 0; }

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);

    static struct nk_scroll log_scroll = {};
    UseMonoFont(true);
    if (nk_group_scrolled_begin(g_ctx, &log_scroll, "Log",
                                NK_WINDOW_BORDER)) {
        std::string snap = Console::Snapshot();
        // Tag colors for log lines.
        size_t start = 0;
        while (start <= snap.size()) {
            size_t nl = snap.find('\n', start);
            std::string line = (nl == std::string::npos)
                                   ? snap.substr(start)
                                   : snap.substr(start, nl - start);
            nk_color col = Nk(214, 219, 227);
            if (line.rfind("[-]", 0) == 0) col = Nk(222, 82, 71);
            else if (line.rfind("[!]", 0) == 0) col = Nk(232, 158, 41);
            else if (line.rfind("[+]", 0) == 0) col = Nk(51, 184, 115);
            if (!line.empty()) nk_label_colored(g_ctx, line.c_str(), NK_TEXT_LEFT, col);
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        nk_group_scrolled_end(g_ctx);
    } else {
        nk_group_scrolled_end(g_ctx);
    }
    UseMonoFont(false);
}

void RenderOffsetsTab() {
    OffsetProfiles::LoadProfiles();  // idempotent
    auto profiles = OffsetProfiles::ListProfiles();
    std::string running = OffsetProfiles::RunningVersionHash();

    if (profiles.empty()) {
        nk_label_colored(g_ctx, "No offset profiles found on disk", NK_TEXT_LEFT,
                         Nk(232, 158, 41));
        nk_label(g_ctx,
                 "Drop an rbxoffsets dump (version-*.txt) into %APPDATA%\\ExoGen\\"
                 "offsets_profiles and press Rescan — no rebuild needed.",
                 NK_TEXT_LEFT);
    } else {
        nk_layout_row_static(g_ctx, 24, 0, 1);
        for (const auto& p : profiles) {
            if (p.active) {
                nk_label_colored(g_ctx, "● active", NK_TEXT_LEFT, Nk(51, 120, 240));
            } else {
                nk_label_colored(g_ctx, "○", NK_TEXT_LEFT, Nk(130, 135, 148));
            }
            nk_labelf(g_ctx, NK_TEXT_LEFT, " %s  (%zu offsets, %s)",
                      p.version.c_str(), p.entries,
                      p.bundled ? "bundled" : "user");
            if (p.active) {
                nk_label_colored(g_ctx, "ACTIVE", NK_TEXT_LEFT, Nk(51, 120, 240));
            }
        }
        nk_layout_row_static(g_ctx, 30, 0, 2);
        if (nk_button_text(g_ctx, "Rescan", -1)) {
            OffsetProfiles::Invalidate();
            OffsetProfiles::LoadProfiles();
        }
        if (!running.empty())
            nk_labelf(g_ctx, NK_TEXT_LEFT, "running build: %s", running.c_str());
        else
            nk_label(g_ctx, "running build: unknown (inject first)", NK_TEXT_LEFT);
    }

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);

    // Live calibration report from the injected core.
    bool connected = IPC::IsConnected();
    if (!connected) {
        nk_label_colored(g_ctx, "Core not attached — inject ExoGen.dll first",
                         NK_TEXT_LEFT, Nk(232, 158, 41));
        nk_label(g_ctx,
                 "The offsets report is produced by the core after it "
                 "pattern-scans the running Roblox build. It shows every "
                 "entry as FOUND (RVA) or UNKNOWN (needs a new pattern; see "
                 "docs/OFFSETS.md for the recipe).",
                 NK_TEXT_LEFT);
        return;
    }

    nk_layout_row_static(g_ctx, 30, 0, 1);
    if (nk_button_text(g_ctx, "Request fresh report", -1)) {
        IPC::SendToDll(IPC::Msg::kReqOffsets);
    }

    std::string report;
    {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        report = g_offsets_report;
    }
    if (report.empty()) {
        nk_label(g_ctx, "waiting for the core report...", NK_TEXT_LEFT);
        return;
    }

    UseMonoFont(true);
    static struct nk_scroll off_scroll = {};
    if (nk_group_scrolled_begin(g_ctx, &off_scroll, "Offsets",
                                NK_WINDOW_BORDER)) {
        size_t start = 0;
        while (start <= report.size()) {
            size_t nl = report.find('\n', start);
            std::string line = (nl == std::string::npos)
                                   ? report.substr(start)
                                   : report.substr(start, nl - start);
            nk_color col = Nk(110, 118, 132);
            if (line.find("UNKNOWN") != std::string::npos) col = Nk(232, 158, 41);
            else if (line.rfind("FOUND", 0) == 0) col = Nk(51, 184, 115);
            if (!line.empty()) nk_label_colored(g_ctx, line.c_str(), NK_TEXT_LEFT, col);
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        nk_group_scrolled_end(g_ctx);
    } else {
        nk_group_scrolled_end(g_ctx);
    }
    UseMonoFont(false);
}

void RenderSettingsTab() {
    auto& cfg = Config::Get();

    nk_label(g_ctx, "Overlay", NK_TEXT_LEFT);
    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_labelf(g_ctx, NK_TEXT_LEFT, "Overlay hotkey (virtual-key code): %d",
              cfg.overlay_hotkey);
    nk_label(g_ctx, "(INSERT=45 HOME=36 END=35 PGUP=33 PGDN=34 F5=116 F6=117 F7=118)",
             NK_TEXT_LEFT);
    static const int kHotkeys[] = {45, 36, 35, 33, 34, 116, 117, 118};
    static const char* kNames[]  = {"INSERT", "HOME", "END", "PGUP", "PGDN", "F5", "F6", "F7"};
    nk_layout_row_static(g_ctx, 26, 0, 8);
    for (int i = 0; i < 8; ++i) {
        if (nk_button_text(g_ctx, kNames[i], -1)) cfg.overlay_hotkey = kHotkeys[i];
    }
    nk_layout_row_dynamic(g_ctx, 0, 1);
    nk_slider_int(g_ctx, 10, &cfg.editor_font_size, 24, 1);

    nk_label(g_ctx, "Behavior", NK_TEXT_LEFT);
    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    { int v = cfg.auto_execute_on_attach; nk_checkbox_label(g_ctx, "Auto-execute on attach (core)", &v); cfg.auto_execute_on_attach = v != 0; }
    { int v = cfg.editor_autosave; nk_checkbox_label(g_ctx, "Editor autosave", &v); cfg.editor_autosave = v != 0; }
    { int v = cfg.enable_console; nk_checkbox_label(g_ctx, "Core console window", &v); cfg.enable_console = v != 0; }
    nk_layout_row_dynamic(g_ctx, 0, 1);
    nk_slider_int(g_ctx, 1000, &cfg.http_timeout_ms, 60000, 1000);
    nk_label(g_ctx, "Scripts folder (inside workspace):", NK_TEXT_LEFT);
    nk_layout_row_dynamic(g_ctx, 30, 1);
    {
        static char folder_buf[256];
        std::snprintf(folder_buf, sizeof(folder_buf), "%s", cfg.scripts_folder.c_str());
        int len = static_cast<int>(std::strlen(folder_buf));
        nk_edit_string(g_ctx, NK_EDIT_FIELD, folder_buf, &len,
                       static_cast<int>(sizeof(folder_buf) - 1), nk_filter_default);
        cfg.scripts_folder = folder_buf;
    }

    nk_label(g_ctx, "Appearance", NK_TEXT_LEFT);
    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_label(g_ctx, "Theme: dark (only theme in this release)", NK_TEXT_LEFT);

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_layout_row_static(g_ctx, 30, 0, 2);
    if (nk_button_text(g_ctx, "Save settings", -1)) {
        Config::Save();
        Console::Info("Settings saved to %APPDATA%\\ExoGen\\config.ini");
        Console::Info("Hotkey/folder changes apply on the next injection");
    }
    if (nk_button_text(g_ctx, "Open workspace folder", -1)) {
        ShellExecuteW(nullptr, L"open", WorkspaceDir().c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
    }

    nk_layout_row_dynamic(g_ctx, 8.0f, 1);
    nk_labelf(g_ctx, NK_TEXT_LEFT, "ExoGen v%s — Roblox Luau executor (educational)",
              EXOGEN_VERSION);
}

void RenderMainWindow(int width, int height) {
    // Full-screen frameless window.
    nk_clear(g_ctx);
    if (nk_begin(g_ctx, "ExoGen",
                 nk_rect(0, 0, static_cast<float>(width), static_cast<float>(height)),
                 NK_WINDOW_BORDER | NK_WINDOW_TITLE)) {
        // Header: brand + version + connection status.
        bool connected = IPC::IsConnected();
        nk_layout_row_static(g_ctx, 26, 0, 3);
        nk_label_colored(g_ctx, "ExoGen", NK_TEXT_LEFT, Nk(51, 120, 240));
        nk_labelf(g_ctx, NK_TEXT_LEFT, "v%s", EXOGEN_VERSION);
        nk_label_colored(g_ctx, connected ? "CORE ATTACHED" : "CORE OFFLINE",
                         NK_TEXT_RIGHT,
                         connected ? Nk(51, 184, 115) : Nk(110, 118, 132));

        nk_layout_row_dynamic(g_ctx, 8.0f, 1);

        // Tab bar.
        const char* tabs[] = {"Injector", "Editor", "Scripts", "Console",
                              "Offsets", "Settings"};
        nk_layout_row_static(g_ctx, 30, 0, 6);
        for (int i = 0; i < 6; ++i) {
            if (nk_button_text(g_ctx, tabs[i], -1)) g_page = static_cast<Page>(i);
        }

        nk_layout_row_dynamic(g_ctx, 8.0f, 1);

        // Content area (scrollable).
        nk_layout_row_dynamic(g_ctx, 0, 1);
        switch (g_page) {
            case Page::Injector: RenderInjectorTab(); break;
            case Page::Editor:   RenderEditorTab();   break;
            case Page::Scripts:  RenderScriptsTab();  break;
            case Page::Console:  RenderConsoleTab();  break;
            case Page::Offsets:  RenderOffsetsTab();  break;
            case Page::Settings: RenderSettingsTab(); break;
        }
    }
    nk_end(g_ctx);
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
        fs::path log_dir = appdata ? fs::path(appdata) / L"ExoGen"
                                   : fs::temp_directory_path() / "ExoGen";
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
    Console::Info("ExoGen host ready (pipe " +
                  std::string("\\\\.\\pipe\\ExoGenIPC") + ")");

    // Window/taskbar icon from the embedded resource (id 1).
    HICON hAppIcon = reinterpret_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
                      hInstance, hAppIcon, nullptr, nullptr,
                      nullptr, L"ExoGenHost", hAppIcon};
    RegisterClassExW(&wc);

    int win_w = 980, win_h = 620;
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + ((work.right - work.left) - win_w) / 2;
    int y = work.top + ((work.bottom - work.top) - win_h) / 2;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"ExoGen",
                             WS_OVERLAPPEDWINDOW, x, y, win_w, win_h, nullptr,
                             nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) {
        MessageBoxW(nullptr, L"Failed to create the main window.",
                    L"ExoGen", MB_OK | MB_ICONERROR);
        return 1;
    }

    EnableGlassWindow(g_hwnd);  // dark titlebar

    // Nuklear initialization on the window's device context.
    HDC dc = GetDC(g_hwnd);
    if (!dc) {
        MessageBoxW(nullptr, L"Failed to acquire the window device context.",
                    L"ExoGen", MB_OK | MB_ICONERROR);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    RECT client = {};
    GetClientRect(g_hwnd, &client);
    unsigned win_w_u = static_cast<unsigned>(client.right - client.left);
    unsigned win_h_u = static_cast<unsigned>(client.bottom - client.top);
    if (win_w_u == 0 || win_h_u == 0) { win_w_u = win_w; win_h_u = win_h; }

    // Fonts: Segoe UI for body, Consolas for mono panes.
    g_font_body = nk_gdifont_create("Segoe UI", 15);
    g_font_mono = nk_gdifont_create("Consolas", 14);
    if (!g_font_body) g_font_body = nk_gdifont_create("Arial", 15);
    if (!g_font_mono) g_font_mono = g_font_body;
    g_font_cur = nullptr;

    g_ctx = nk_gdi_init(g_font_body, dc, win_w_u, win_h_u);
    if (!g_ctx) {
        MessageBoxW(nullptr,
                    L"Nuklear GUI initialization failed.\n"
                    L"Check the log at %APPDATA%\\ExoGen\\log.txt for details.",
                    L"ExoGen", MB_OK | MB_ICONERROR);
        if (g_font_body) nk_gdifont_del(g_font_body);
        if (g_font_mono && g_font_mono != g_font_body) nk_gdifont_del(g_font_mono);
        ReleaseDC(g_hwnd, dc);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }
    ApplyDarkTheme();

    // Starter script.
    {
        static const char k_starter[] =
            "-- ExoGen — Luau script editor\n"
            "-- Execute: button or Ctrl+Enter   Save: button or Ctrl+S\n"
            "-- Scripts live in %APPDATA%\\ExoGen\\workspace\\scripts\n\n"
            "print(\"hello from ExoGen!\")\n";
        size_t n = sizeof(k_starter) - 1;
        if (n >= sizeof(g_editor_buf)) n = sizeof(g_editor_buf) - 1;
        std::memcpy(g_editor_buf, k_starter, n);
        g_editor_len = static_cast<int>(n);
        g_editor_buf[g_editor_len] = '\0';
        g_editor = k_starter;
    }

    ShowWindow(g_hwnd, nCmdShow ? nCmdShow : SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    MSG msg = {};
    while (g_running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_running = false;
        }
        if (!g_running) break;

        try {  // an escaping throw would std::terminate the GUI — stop instead
            // Re-fetch the client size in case the window was resized.
            RECT cr = {};
            GetClientRect(g_hwnd, &cr);
            unsigned w = static_cast<unsigned>(cr.right - cr.left);
            unsigned h = static_cast<unsigned>(cr.bottom - cr.top);
            if (w == 0 || h == 0) continue;

            RenderMainWindow(static_cast<int>(w), static_cast<int>(h));
            nk_gdi_render(Nk(11, 13, 18));  // clear color
        } catch (...) {
            Console::Error("Unhandled error in the render loop — stopping");
            break;
        }
    }

    // Cleanup.
    if (g_ctx) nk_gdi_shutdown();
    if (g_font_body) nk_gdifont_del(g_font_body);
    if (g_font_mono && g_font_mono != g_font_body) nk_gdifont_del(g_font_mono);
    ReleaseDC(g_hwnd, dc);
    DestroyWindow(g_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}
