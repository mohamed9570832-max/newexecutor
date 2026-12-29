#include "gui/gui.hpp"

#include "core/console.hpp"
#include "core/hooks.hpp"
#include "core/offsets.hpp"
#include "ipc/client.hpp"
#include "unc/environment.hpp"
#include "unc/fs.hpp"
#include "unc/lua.hpp"
#include "utils/config.hpp"

#include "thirdparty/nuklear/nuklear.h"
#include "thirdparty/nuklear/nuklear_d3d11.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace GUI {

namespace {

struct nk_context* g_ctx = nullptr;
ID3D11DeviceContext* g_render_ctx = nullptr;
int g_width = 0;
int g_height = 0;

// Editor state (Nuklear edit buffers are contiguous, NUL-terminated, fixed).
char g_editor_buf[1 << 20];
int g_editor_len = 0;
char g_script_name[128] = "example.lua";

std::vector<std::string> g_script_list;
bool g_scan_needed = true;
char g_new_script_name[128] = "";

int g_active_tab = 0;  // 0=Editor, 1=Scripts, 2=Console, 3=Settings, 4=About

nk_color Nk(unsigned r, unsigned g, unsigned b, unsigned a = 255) {
    return nk_color{static_cast<nk_byte>(r), static_cast<nk_byte>(g),
                    static_cast<nk_byte>(b), static_cast<nk_byte>(a)};
}

void ApplyDarkTheme() {
    // Nuklear v4 stores colors in a per-widget style, not a flat array.
    // nk_style_from_table applies a color table to every widget style at once.
    nk_color table[NK_COLOR_COUNT] = {};
    table[NK_COLOR_TEXT]                 = Nk(224, 227, 233);
    table[NK_COLOR_WINDOW]               = Nk(14, 16, 22);
    table[NK_COLOR_HEADER]               = Nk(22, 26, 34);
    table[NK_COLOR_BORDER]               = Nk(48, 54, 66);
    table[NK_COLOR_BUTTON]               = Nk(26, 30, 38);
    table[NK_COLOR_BUTTON_HOVER]         = Nk(38, 44, 56);
    table[NK_COLOR_BUTTON_ACTIVE]        = Nk(48, 54, 66);
    table[NK_COLOR_TOGGLE]               = Nk(26, 30, 38);
    table[NK_COLOR_TOGGLE_HOVER]         = Nk(38, 44, 56);
    table[NK_COLOR_TOGGLE_CURSOR]        = Nk(51, 120, 240);
    table[NK_COLOR_SELECT]               = Nk(30, 34, 42);
    table[NK_COLOR_SELECT_ACTIVE]        = Nk(51, 120, 240, 70);
    table[NK_COLOR_SLIDER]               = Nk(20, 24, 32);
    table[NK_COLOR_SLIDER_CURSOR]        = Nk(51, 120, 240);
    table[NK_COLOR_SLIDER_CURSOR_HOVER]  = Nk(72, 143, 255);
    table[NK_COLOR_SLIDER_CURSOR_ACTIVE] = Nk(72, 143, 255);
    table[NK_COLOR_PROPERTY]             = Nk(22, 26, 34);
    table[NK_COLOR_EDIT]                 = Nk(18, 22, 28);
    table[NK_COLOR_EDIT_CURSOR]          = Nk(72, 143, 255);
    table[NK_COLOR_COMBO]                = Nk(26, 30, 38);
    table[NK_COLOR_CHART]                = Nk(130, 135, 148);
    table[NK_COLOR_CHART_COLOR]          = Nk(26, 30, 38);
    table[NK_COLOR_CHART_COLOR_HIGHLIGHT] = Nk(222, 82, 71);
    table[NK_COLOR_SCROLLBAR]            = Nk(0, 0, 0, 0);
    table[NK_COLOR_SCROLLBAR_CURSOR]     = Nk(60, 66, 80);
    table[NK_COLOR_SCROLLBAR_CURSOR_HOVER] = Nk(80, 88, 104);
    table[NK_COLOR_SCROLLBAR_CURSOR_ACTIVE] = Nk(100, 108, 126);
    table[NK_COLOR_TAB_HEADER]           = Nk(22, 26, 34);
    table[NK_COLOR_KNOB]                 = Nk(26, 30, 38);
    table[NK_COLOR_KNOB_CURSOR]          = Nk(51, 120, 240);
    table[NK_COLOR_KNOB_CURSOR_HOVER]    = Nk(72, 143, 255);
    table[NK_COLOR_KNOB_CURSOR_ACTIVE]   = Nk(72, 143, 255);
    nk_style_from_table(g_ctx, table);
}

void RefreshScriptList() {
    g_script_list = FS::List("");
    g_scan_needed = false;
}

void RenderEditorTab(struct nk_context* ctx) {
    auto L = Hooks::CapturedLuaState();

    nk_layout_row_static(ctx, 28, 0, 3);
    nk_label(ctx, "File:", NK_TEXT_LEFT);
    int name_len = static_cast<int>(std::strlen(g_script_name));
    nk_edit_string(ctx, NK_EDIT_FIELD, g_script_name, &name_len,
                   static_cast<int>(sizeof(g_script_name) - 1), nk_filter_default);
    if (nk_button_text(ctx, "Execute", -1)) {
        if (L) {
            std::string src(g_editor_buf, static_cast<size_t>(g_editor_len));
            Environment::ExecuteString(src, g_script_name);
        } else {
            Console::Warn("Cannot execute: no Lua state captured");
        }
    }

    nk_layout_row_static(ctx, 28, 0, 3);
    if (nk_button_text(ctx, "Save", -1)) {
        std::string src(g_editor_buf, static_cast<size_t>(g_editor_len));
        FS::Write(g_script_name, src);
        Console::Info(std::string("Saved ") + g_script_name);
        g_scan_needed = true;
    }
    if (nk_button_text(ctx, "Clear", -1)) {
        g_editor_len = 0;
        g_editor_buf[0] = '\0';
    }
    if (nk_button_text(ctx, "Rescan scripts", -1)) g_scan_needed = true;

    nk_layout_row_dynamic(ctx, 8.0f, 1);
    nk_label(ctx, "Ctrl+Enter executes", NK_TEXT_LEFT);
    nk_layout_row_dynamic(ctx, 8.0f, 1);

    static struct nk_scroll editor_scroll = {};
    if (nk_group_scrolled_begin(ctx, &editor_scroll, "Editor",
                                NK_WINDOW_BORDER)) {
        int len = g_editor_len;
        nk_edit_string(ctx, NK_EDIT_EDITOR, g_editor_buf, &len,
                       static_cast<int>(sizeof(g_editor_buf) - 1), nk_filter_default);
        g_editor_len = len;
        if (g_editor_len < static_cast<int>(sizeof(g_editor_buf)) - 1)
            g_editor_buf[g_editor_len] = '\0';
        nk_group_scrolled_end(ctx);
    } else {
        nk_group_scrolled_end(ctx);
    }
}

void RenderScriptsTab(struct nk_context* ctx) {
    if (g_scan_needed) RefreshScriptList();

    nk_layout_row_static(ctx, 28, 0, 3);
    if (nk_button_text(ctx, "Refresh", -1)) g_scan_needed = true;
    int nn_len = static_cast<int>(std::strlen(g_new_script_name));
    nk_edit_string(ctx, NK_EDIT_FIELD, g_new_script_name, &nn_len,
                   static_cast<int>(sizeof(g_new_script_name) - 1), nk_filter_default);
    if (nk_button_text(ctx, "New", -1) && g_new_script_name[0]) {
        std::string path = g_new_script_name;
        if (path.find(".lua") == std::string::npos) path += ".lua";
        FS::Write(path, "-- new script\n");
        g_scan_needed = true;
        g_new_script_name[0] = 0;
    }

    nk_layout_row_dynamic(ctx, 8.0f, 1);

    static int selected = -1;
    nk_layout_row_dynamic(ctx, 0, 2);
    if (nk_group_begin(ctx, "scripts", NK_WINDOW_BORDER)) {
        nk_layout_row_dynamic(ctx, 26, 1);
        for (int i = 0; i < static_cast<int>(g_script_list.size()); ++i) {
            nk_bool sel = (i == selected);
            if (nk_selectable_label(ctx, g_script_list[i].c_str(),
                                    NK_TEXT_LEFT, &sel)) selected = i;
        }
        nk_group_end(ctx);
    }

    if (nk_group_begin(ctx, "actions", NK_WINDOW_BORDER)) {
        if (selected >= 0 && selected < static_cast<int>(g_script_list.size())) {
            const std::string& name = g_script_list[selected];
            nk_labelf(ctx, NK_TEXT_LEFT, "Selected: %s", name.c_str());
            nk_layout_row_static(ctx, 28, 0, 3);
            if (nk_button_text(ctx, "Load into editor", -1)) {
                auto content = FS::Read(name);
                if (content) {
                    size_t n = content->size();
                    if (n >= sizeof(g_editor_buf)) n = sizeof(g_editor_buf) - 1;
                    std::memcpy(g_editor_buf, content->data(), n);
                    g_editor_len = static_cast<int>(n);
                    g_editor_buf[g_editor_len] = '\0';
                    std::strncpy(g_script_name, name.c_str(),
                                 sizeof(g_script_name) - 1);
                    g_script_name[sizeof(g_script_name) - 1] = '\0';
                    g_active_tab = 0;  // jump to editor
                }
            }
            if (nk_button_text(ctx, "Execute", -1)) {
                auto content = FS::Read(name);
                if (content && Hooks::CapturedLuaState()) {
                    Environment::ExecuteString(*content, name.c_str());
                } else if (content) {
                    Console::Warn("Cannot execute: no Lua state captured");
                }
            }
            if (nk_button_text(ctx, "Delete", -1)) {
                FS::Delete(name);
                g_scan_needed = true;
                selected = -1;
            }
        } else {
            nk_label(ctx, "select a script on the left", NK_TEXT_LEFT);
        }
        nk_group_end(ctx);
    }
}

void RenderConsoleTab(struct nk_context* ctx) {
    nk_layout_row_static(ctx, 28, 0, 2);
    if (nk_button_text(ctx, "Clear", -1)) Console::Clear();
    if (nk_button_text(ctx, "Copy all", -1)) {
        // Clipboard via the Win32 API (the D3D11 backend has no clipboard).
        std::string snap = Console::Snapshot();
        if (!snap.empty() && OpenClipboard(nullptr)) {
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
    nk_layout_row_dynamic(ctx, 8.0f, 1);

    static struct nk_scroll log_scroll = {};
    if (nk_group_scrolled_begin(ctx, &log_scroll, "Log",
                                NK_WINDOW_BORDER)) {
        const std::string& log = Console::Snapshot();
        size_t start = 0;
        while (start <= log.size()) {
            size_t end = log.find('\n', start);
            std::string line = (end == std::string::npos)
                                   ? log.substr(start)
                                   : log.substr(start, end - start);
            if (!line.empty()) nk_label(ctx, line.c_str(), NK_TEXT_LEFT);
            if (end == std::string::npos) break;
            start = end + 1;
        }
        nk_group_scrolled_end(ctx);
    } else {
        nk_group_scrolled_end(ctx);
    }
}

void RenderSettingsTab(struct nk_context* ctx) {
    auto& cfg = Config::Get();

    nk_label(ctx, "Settings", NK_TEXT_LEFT);
    nk_layout_row_dynamic(ctx, 8.0f, 1);
    { nk_bool v = cfg.enable_console; nk_checkbox_label(ctx, "Enable console logging", &v); cfg.enable_console = v; }
    { nk_bool v = cfg.auto_execute_on_attach; nk_checkbox_label(ctx, "Auto-execute on attach", &v); cfg.auto_execute_on_attach = v; }
    { nk_bool v = cfg.editor_autosave; nk_checkbox_label(ctx, "Editor autosave", &v); cfg.editor_autosave = v; }
    nk_layout_row_dynamic(ctx, 0, 1);
    nk_slider_int(ctx, 10, &cfg.editor_font_size, 24, 1);
    nk_layout_row_dynamic(ctx, 0, 1);
    nk_slider_int(ctx, 1000, &cfg.http_timeout_ms, 60000, 1000);

    nk_layout_row_dynamic(ctx, 8.0f, 1);
    nk_layout_row_static(ctx, 28, 0, 2);
    if (nk_button_text(ctx, "Save settings", -1)) {
        Config::Save();
        Console::Info("Config saved");
    }
    if (nk_button_text(ctx, "Rescan offsets", -1)) {
        Offsets::Invalidate();
        Offsets::Scan();
        IPC::SendOffsetsReport();
        Console::Info("Offset cache invalidated and re-scanned");
    }

    nk_layout_row_dynamic(ctx, 8.0f, 1);
    nk_labelf(ctx, NK_TEXT_LEFT, "Workspace: %s",
              FS::Workspace().string().c_str());
    nk_label(ctx, "Config: %APPDATA%\\ExoGen\\config.ini", NK_TEXT_LEFT);
}

void RenderAboutTab(struct nk_context* ctx) {
    nk_label(ctx, "ExoGen — Roblox Luau Executor", NK_TEXT_LEFT);
    nk_label(ctx, "Version 1.0.0", NK_TEXT_LEFT);
    nk_layout_row_dynamic(ctx, 8.0f, 1);

    auto L = Hooks::CapturedLuaState();
    nk_label(ctx, "Lua state:", NK_TEXT_LEFT);
    if (L) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%llX",
                      static_cast<unsigned long long>(L));
        nk_label_colored(ctx, buf, NK_TEXT_LEFT, Nk(51, 184, 115));
    } else {
        nk_label_colored(ctx, "not attached", NK_TEXT_LEFT, Nk(222, 82, 71));
    }

    nk_label(ctx, "Luau API:", NK_TEXT_LEFT);
    if (Luau::IsResolved()) {
        nk_label_colored(ctx, "resolved", NK_TEXT_LEFT, Nk(51, 184, 115));
    } else {
        nk_label_colored(ctx, "unresolved", NK_TEXT_LEFT, Nk(222, 82, 71));
    }
}

}  // namespace

bool InitOverlay(ID3D11Device* device, ID3D11DeviceContext* context,
                 int width, int height) {
    if (g_ctx) return true;  // already initialized
    g_render_ctx = context;
    g_width = width;
    g_height = height;
    g_ctx = nk_d3d11_init(device, width, height, 4096, 2048);
    if (!g_ctx) {
        Console::Error("Nuklear overlay init failed");
        return false;
    }
    // Bake the default font into the D3D11 font atlas so text renders.
    struct nk_font_atlas* atlas = nullptr;
    nk_d3d11_font_stash_begin(&atlas);
    nk_d3d11_font_stash_end();
    ApplyDarkTheme();
    Console::Info("Nuklear overlay initialized");
    return true;
}

void ResizeOverlay(int width, int height) {
    g_width = width;
    g_height = height;
    if (g_ctx) nk_d3d11_resize(g_render_ctx, width, height);
}

bool HandleEvent(void* hwnd, unsigned int msg,
                 unsigned long long wparam, unsigned long long lparam) {
    if (!g_ctx) return false;
    return nk_d3d11_handle_event(static_cast<HWND>(hwnd), msg,
                                 static_cast<WPARAM>(wparam),
                                 static_cast<LPARAM>(lparam)) != 0;
}

void Shutdown() {
    if (g_ctx) {
        nk_d3d11_shutdown();
        g_ctx = nullptr;
    }
    g_render_ctx = nullptr;
}

void LoadScriptToEditor(const std::string& source) {
    size_t n = source.size();
    if (n >= sizeof(g_editor_buf)) n = sizeof(g_editor_buf) - 1;
    std::memcpy(g_editor_buf, source.data(), n);
    g_editor_len = static_cast<int>(n);
    g_editor_buf[g_editor_len] = '\0';
}

void Render() {
    if (!g_ctx) return;

    nk_clear(g_ctx);

    if (nk_begin(g_ctx, "ExoGen",
                 nk_rect(10, 10, g_width > 20 ? g_width - 20 : 400,
                         g_height > 20 ? g_height - 20 : 300),
                 NK_WINDOW_BORDER | NK_WINDOW_TITLE)) {
        auto L = Hooks::CapturedLuaState();
        if (L) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "attached  (Lua 0x%llX)",
                          static_cast<unsigned long long>(L));
            nk_label_colored(g_ctx, buf, NK_TEXT_LEFT, Nk(51, 184, 115));
        } else {
            nk_label_colored(g_ctx, "waiting for a Lua state...", NK_TEXT_LEFT,
                             Nk(222, 82, 71));
        }
        nk_label(g_ctx, "  |  hotkey: INSERT", NK_TEXT_LEFT);

        nk_layout_row_dynamic(g_ctx, 8.0f, 1);

        // Tab bar.
        const char* tabs_labels[] = {"Editor", "Scripts", "Console", "Settings", "About"};
        nk_layout_row_static(g_ctx, 28, 0, 5);
        for (int i = 0; i < 5; ++i) {
            if (nk_button_text(g_ctx, tabs_labels[i], -1)) g_active_tab = i;
        }

        nk_layout_row_dynamic(g_ctx, 8.0f, 1);

        switch (g_active_tab) {
            case 0: RenderEditorTab(g_ctx); break;
            case 1: RenderScriptsTab(g_ctx); break;
            case 2: RenderConsoleTab(g_ctx); break;
            case 3: RenderSettingsTab(g_ctx); break;
            case 4: RenderAboutTab(g_ctx); break;
        }
    }
    nk_end(g_ctx);

    if (g_render_ctx) nk_d3d11_render(g_render_ctx, NK_ANTI_ALIASING_ON);
}

}  // namespace GUI
