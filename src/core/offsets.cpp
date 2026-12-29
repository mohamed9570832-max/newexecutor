// Central offsets system.
//
// Roblox ships a new client every 1-4 days and internal layouts shift between
// builds, so nothing here is hardcoded. Every value is re-derived by pattern
// scanning at runtime (see offset_scanner.cpp and unc/lua_api.cpp) and then
// validated against the module image. The Roblox build version is read from the
// module's version resource so results can be cached per build.
//
// Because the main module is ASLR'd on every launch, we never cache absolute
// addresses: the cache stores RVAs (and raw field offsets), which stay valid
// for a given build version. If a pattern broke on a new build, you can drop a
// manual override line into %APPDATA%\RobRush\offsets\<version>.ini and it will
// fill the gap on the next run.
//
// Everything that could not be measured is left visibly incomplete (found ==
// false) rather than faked.

#include "core/offsets.hpp"

#include "core/console.hpp"
#include "core/offset_profiles.hpp"
#include "core/offset_scanner.hpp"
#include "unc/lua.hpp"
#include "utils/memory.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <winver.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include <filesystem>

namespace Offsets {

namespace {

std::mutex g_mu;
std::vector<Entry> g_entries;
bool g_scanned = false;
std::string g_build = "unknown";

uintptr_t g_base = 0;
uintptr_t g_end = 0;

bool ModuleBounds(uintptr_t base, uintptr_t& end) {
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return false;
    end = base + nt->OptionalHeader.SizeOfImage;
    return true;
}

// Record an address. For RVAs we validate it lands inside the module image; an
// address outside the module is rejected rather than trusted.
void AddEntry(std::vector<Entry>& out, const std::string& cat,
              const std::string& name, uintptr_t addr, bool is_rva) {
    Entry e;
    e.category = cat;
    e.name = name;
    e.is_rva = is_rva;
    if (addr == 0) {
        e.found = false;
        out.push_back(e);
        return;
    }
    if (is_rva) {
        if (addr >= g_base && addr < g_end) {
            e.value = addr - g_base;
            e.found = true;
        } else {
            e.found = false;  // outside the module — reject
        }
    } else {
        e.value = addr;  // already a relative field offset
        e.found = true;
    }
    out.push_back(e);
}

std::filesystem::path CacheFile(const std::string& version) {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    _wdupenv_s(&appdata, &len, L"APPDATA");
    std::filesystem::path dir;
    if (appdata) {
        dir = std::filesystem::path(appdata) / "RobRush" / "offsets";
        free(appdata);
    } else {
        dir = std::filesystem::temp_directory_path() / "RobRush" / "offsets";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir / (version + ".ini");
}

void SaveCache() {
    try {
        std::ofstream f(CacheFile(g_build), std::ios::trunc);
        if (!f) return;
        f << "# RobRush offsets cache — keyed by Roblox build version\n";
        f << "# value is an RVA for functions, a raw offset for field offsets\n";
        for (const auto& e : g_entries) {
            if (!e.found) continue;  // only cache values we actually measured
            f << e.name << "=" << e.value << " " << (e.is_rva ? 1 : 0) << "\n";
        }
    } catch (...) {
    }
}

// Fill gaps for entries we could not scan this run using the manually
// maintained cache file. This is the recovery path when a pattern breaks on a
// new build and you want to keep executing without a rebuild.
void FillFromCache() {
    try {
        std::ifstream f(CacheFile(g_build));
        if (!f) return;
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string name = line.substr(0, eq);
            std::string rest = line.substr(eq + 1);
            size_t sp = rest.find(' ');
            std::string vstr = (sp == std::string::npos) ? rest : rest.substr(0, sp);
            std::string rstr = (sp == std::string::npos) ? "1" : rest.substr(sp + 1);
            uintptr_t v = 0;
            try {
                v = std::stoull(vstr, nullptr, 0);
            } catch (...) {
                continue;
            }
            if (v == 0) continue;  // a zero address is never valid
            bool is_rva = (!rstr.empty() && rstr[0] == '1');
            for (auto& e : g_entries) {
                if (e.name != name || e.found) continue;
                if (is_rva) {
                    if (v < (g_end - g_base)) {
                        e.value = v;
                        e.is_rva = true;
                        e.found = true;
                    }
                } else {
                    e.value = v;
                    e.is_rva = false;
                    e.found = true;
                }
                if (e.found) {
                    Console::Warn("Offsets: '" + name + "' filled from manual cache");
                }
            }
        }
    } catch (...) {
    }
}

// Same as IsExecutionReady() but assumes g_mu is already held (Scan() calls
// it while holding the lock, so the public locking version cannot be reused
// there without deadlocking on a non-recursive mutex).
bool IsExecutionReadyLocked() {
    bool sc = false, ll = false;
    for (const auto& e : g_entries) {
        if (e.name == "ScriptContext" && e.found) sc = true;
        if (e.name == "luau_load" && e.found) ll = true;
    }
    return sc && ll && Luau::IsResolved();
}

}  // namespace

std::string BuildVersion() {
    // Prefer the install-folder version hash (e.g. "version-dad5a61e875c45b3").
    // It is what the dump profiles are keyed by and it changes on every push,
    // which also makes the per-build offsets cache more precise than the
    // numeric ProductVersion (which sometimes stays constant across pushes).
    {
        std::string hash = OffsetProfiles::RunningVersionHash();
        if (!hash.empty()) return hash;
    }

    HMODULE hMod = GetModuleHandleW(L"RobloxPlayerBeta.exe");
    if (!hMod) return "unknown";
    wchar_t path[MAX_PATH] = {0};
    if (!GetModuleFileNameW(hMod, path, MAX_PATH)) return "unknown";

    DWORD dummy = 0;
    DWORD size = GetFileVersionInfoSizeW(path, &dummy);
    if (!size) return "unknown";

    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path, 0, size, buf.data())) return "unknown";

    void* pv = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", &pv, &len) || !pv) return "unknown";

    auto* ff = static_cast<VS_FIXEDFILEINFO*>(pv);
    char ver[64] = {0};
    snprintf(ver, sizeof(ver), "%u.%u.%u.%u",
             (ff->dwProductVersionMS >> 16) & 0xFFFF,
             ff->dwProductVersionMS & 0xFFFF,
             (ff->dwProductVersionLS >> 16) & 0xFFFF,
             ff->dwProductVersionLS & 0xFFFF);
    return std::string(ver);
}

bool Scan() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_scanned) return IsExecutionReadyLocked();

    g_base = Mem::ModuleBase(L"RobloxPlayerBeta.exe");
    if (!g_base) {
        Console::Error("Offsets: RobloxPlayerBeta.exe not loaded in this process");
        g_scanned = true;
        return false;
    }
    if (!ModuleBounds(g_base, g_end)) {
        Console::Error("Offsets: Roblox module header is invalid");
        g_scanned = true;
        return false;
    }

    g_build = BuildVersion();
    Console::Info("Offsets: Roblox build " + g_build);

    g_entries.clear();

    // --- Roblox internals ---
    AddEntry(g_entries, "Roblox", "ScriptContext",
             OffsetScanner::ScanForScriptContext(), true);
    AddEntry(g_entries, "Roblox", "TaskScheduler",
             OffsetScanner::ScanForTaskScheduler(), true);
    AddEntry(g_entries, "Roblox", "luau_load",
             OffsetScanner::LuauLoadAddress(), true);
    AddEntry(g_entries, "Roblox", "lua_newthread",
             OffsetScanner::LuaNewThreadAddress(), true);
    AddEntry(g_entries, "Roblox", "DataModel offset",
             OffsetScanner::ScriptContextDataModelOffset(), false);
    AddEntry(g_entries, "Roblox", "ScriptsRunningList offset",
             OffsetScanner::ScriptsRunningListOffset(), false);

    // --- Luau API surface ---
    Luau::Resolve();
    for (const auto& a : Luau::ApiReport()) {
        AddEntry(g_entries, "Luau", a.name, a.address, true);
    }

    // --- Version-matched dump profiles (rbxoffsets) ---
    // The bundled asset + any dump dropped into %APPDATA%\RobRush\offsets_profiles
    // are matched against the running client's install folder (version-<hash>).
    OffsetProfiles::LoadProfiles();
    if (OffsetProfiles::HasActiveProfile()) {
        Entry p;
        p.name = "Profile";
        p.category = "dump";
        p.value = OffsetProfiles::ActiveCount();
        p.is_rva = false;
        p.found = true;
        g_entries.push_back(p);

        uintptr_t fake_ptr = OffsetProfiles::Get("FakeDataModel", "Pointer");
        AddEntry(g_entries, "dump", "FakeDataModel::Pointer", fake_ptr, true);
        Console::Info("Offsets: using dump profile " + OffsetProfiles::ActiveVersion());
    } else {
        Console::Warn("Offsets: no dump profile matches this build (patterns only)");
    }

    FillFromCache();

    size_t found = 0;
    for (const auto& e : g_entries) if (e.found) ++found;
    Console::Info("Offsets: resolved " + std::to_string(found) + "/" +
                  std::to_string(g_entries.size()) + " entries for build " + g_build);

    SaveCache();
    g_scanned = true;
    return IsExecutionReadyLocked();
}

void Invalidate() {
    std::lock_guard<std::mutex> lock(g_mu);
    g_entries.clear();
    g_scanned = false;
    OffsetScanner::Invalidate();
    OffsetProfiles::Invalidate();
    Luau::Invalidate();
    Console::Info("Offsets: cache invalidated; next scan re-derives everything");
}

std::vector<Entry> Report() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_entries;
}

uintptr_t Get(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_base) g_base = Mem::ModuleBase(L"RobloxPlayerBeta.exe");
    for (const auto& e : g_entries) {
        if (e.name == name && e.found) {
            return e.is_rva ? (g_base + e.value) : e.value;
        }
    }
    return 0;
}

bool IsExecutionReady() {
    std::lock_guard<std::mutex> lock(g_mu);
    return IsExecutionReadyLocked();
}

}  // namespace Offsets
