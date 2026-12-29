// Offset profiles implementation. See offset_profiles.hpp for the design.

#include "core/offset_profiles.hpp"
#include "core/console.hpp"

#define WIN32_LEAN_AND_MEAN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

namespace OffsetProfiles {

namespace {

namespace fs = std::filesystem;

struct Profile {
    std::string version;                 // "version-52ce6b53b208434f"
    std::string source;                  // file it came from
    bool bundled = false;                // shipped next to the binary vs user dir
    std::vector<Entry> entries;
};

std::mutex g_mu;
std::vector<Profile> g_profiles;
int g_active = -1;                       // index into g_profiles, -1 = none
bool g_loaded = false;

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string ToLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Parse one dump file. Returns true when it contained a version header.
bool ParseFile(const fs::path& path, Profile& out) {
    std::ifstream f(path);
    if (!f) return false;

    out.source = path.string();
    std::string line;
    while (std::getline(f, line)) {
        auto t = Trim(line);
        if (t.empty()) continue;

        if (t[0] == '#') {
            // "# Roblox Version  : version-xxxx" (also accept ":" variants)
            if (out.version.empty()) {
                auto l = ToLower(t);
                auto pos = l.find("roblox version");
                if (pos != std::string::npos) {
                    auto colon = t.find(':', pos);
                    if (colon != std::string::npos) {
                        auto v = Trim(t.substr(colon + 1));
                        if (v.rfind("version-", 0) == 0) out.version = v;
                    }
                }
            }
            continue;
        }

        // "Class::Property = 0xNNN"
        auto sep = t.find("::");
        if (sep == std::string::npos) continue;
        auto eq = t.find('=', sep);
        if (eq == std::string::npos) continue;

        Entry e;
        e.cls = Trim(t.substr(0, sep));
        e.prop = Trim(t.substr(sep + 2, eq - sep - 2));
        auto vs = Trim(t.substr(eq + 1));
        if (e.cls.empty() || e.prop.empty() || vs.empty()) continue;

        try {
            e.value = std::stoull(vs, nullptr, 0);  // handles 0x and decimal
        } catch (...) {
            continue;
        }
        out.entries.push_back(std::move(e));
    }

    // Headerless dumps still work when the FILE is named like the build
    // (e.g. "version-dad5a61e875c45b3.txt" — the convention we bundle).
    if (out.version.empty()) {
        auto stem = path.stem().string();
        if (stem.rfind("version-", 0) == 0) out.version = stem;
    }
    return !out.version.empty() && !out.entries.empty();
}

std::vector<std::pair<fs::path, bool>> SearchDirs() {
    std::vector<std::pair<fs::path, bool>> dirs;

    // Resolve OUR module (RobRush.dll when injected, RobRush.exe when hosted):
    // GetModuleFileName(nullptr) would return the HOST executable's path
    // (RobloxPlayerBeta.exe) inside the injected process — wrong.
    HMODULE hSelf = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&LoadProfiles), &hSelf);
    wchar_t self[MAX_PATH] = {0};
    GetModuleFileNameW(hSelf, self, MAX_PATH);
    fs::path self_dir = fs::path(self).parent_path();

    // 1. Bundled profiles, shipped next to our binary.
    dirs.emplace_back(self_dir / "assets" / "offsets", true);
    dirs.emplace_back(self_dir / "offsets", true);

    // 2. User profiles (drop any rbxoffsets dump here).
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    if (appdata) {
        dirs.emplace_back(fs::path(appdata) / "RobRush" / "offsets_profiles", false);
        free(appdata);
    }
    return dirs;
}

}  // namespace

size_t LoadProfiles() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_loaded) return g_profiles.size();

    g_profiles.clear();
    g_active = -1;
    const std::string running = RunningVersionHash();

    for (const auto& [dir, bundled] : SearchDirs()) {
        std::error_code ec;
        if (!fs::exists(dir, ec)) continue;
        for (auto& entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto ext = ToLower(entry.path().extension().string());
            if (ext != ".txt" && ext != ".dump") continue;

            Profile p;
            if (!ParseFile(entry.path(), p)) continue;
            p.bundled = bundled;

            // Same version from a LATER search dir overrides the earlier
            // one (user profiles win over bundled copies).
            size_t idx;
            auto it = std::find_if(g_profiles.begin(), g_profiles.end(),
                                   [&](const Profile& q) { return q.version == p.version; });
            if (it == g_profiles.end()) {
                g_profiles.push_back(std::move(p));
                idx = g_profiles.size() - 1;
            } else {
                *it = std::move(p);
                idx = size_t(it - g_profiles.begin());
            }

            // Later dirs win for the running build too.
            if (running == g_profiles[idx].version)
                g_active = static_cast<int>(idx);
        }
    }

    g_loaded = true;
    if (g_active >= 0) {
        Console::Info("Offset profile for " + g_profiles[g_active].version + " (" +
                      std::to_string(g_profiles[g_active].entries.size()) +
                      " offsets)");
    } else if (!g_profiles.empty()) {
        Console::Warn("Offset profiles present but none matches this build (" +
                      running + ")");
    }
    return g_profiles.size();
}

std::string RunningVersionHash() {
    // Roblox installs the client as  ...\Versions\version-<hash>\RobloxPlayerBeta.exe
    // The parent folder name IS the version id.
    HMODULE hMod = GetModuleHandleW(L"RobloxPlayerBeta.exe");
    if (!hMod) return {};
    wchar_t path[MAX_PATH] = {0};
    if (!GetModuleFileNameW(hMod, path, MAX_PATH)) return {};

    fs::path dir = fs::path(path).parent_path();
    std::string name = dir.filename().string();
    if (name.rfind("version-", 0) == 0) return name;

    // Some layouts nest deeper; walk up a couple of levels.
    for (int i = 0; i < 2 && !dir.empty(); ++i) {
        dir = dir.parent_path();
        name = dir.filename().string();
        if (name.rfind("version-", 0) == 0) return name;
    }
    return {};
}

bool HasActiveProfile() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_active >= 0;
}

const std::string& ActiveVersion() {
    static const std::string empty;
    std::lock_guard<std::mutex> lock(g_mu);
    return g_active >= 0 ? g_profiles[g_active].version : empty;
}

size_t ActiveCount() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_active >= 0 ? g_profiles[g_active].entries.size() : 0;
}

uintptr_t Get(const std::string& cls, const std::string& prop) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_active < 0) return 0;
    const auto& entries = g_profiles[g_active].entries;
    std::string c = ToLower(cls), p = ToLower(prop);
    for (const auto& e : entries) {
        if (ToLower(e.cls) == c && ToLower(e.prop) == p) return e.value;
    }
    return 0;
}

const std::vector<Entry>& ActiveEntries() {
    static const std::vector<Entry> empty;
    std::lock_guard<std::mutex> lock(g_mu);
    return g_active >= 0 ? g_profiles[g_active].entries : empty;
}

std::vector<Info> ListProfiles() {
    std::lock_guard<std::mutex> lock(g_mu);
    std::vector<Info> out;
    out.reserve(g_profiles.size());
    for (size_t i = 0; i < g_profiles.size(); ++i) {
        Info info;
        info.version = g_profiles[i].version;
        info.source = g_profiles[i].source;
        info.bundled = g_profiles[i].bundled;
        info.entries = g_profiles[i].entries.size();
        info.active = (static_cast<int>(i) == g_active);
        out.push_back(std::move(info));
    }
    return out;
}

void Invalidate() {
    std::lock_guard<std::mutex> lock(g_mu);
    g_profiles.clear();
    g_active = -1;
    g_loaded = false;
}

}  // namespace OffsetProfiles
