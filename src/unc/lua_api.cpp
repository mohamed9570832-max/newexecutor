#include "unc/lua.hpp"
#include "core/console.hpp"
#include "utils/memory.hpp"

#include <mutex>
#include <string>
#include <vector>

namespace Luau {

namespace {

API g_api{};
std::mutex g_mu;

uintptr_t TryPatterns(const std::vector<std::string>& patterns) {
    auto base = Mem::ModuleBase(L"RobloxPlayerBeta.exe");
    if (!base) return 0;
    for (const auto& p : patterns) {
        auto addr = Mem::PatternScan(base, p);
        if (addr) return addr;
    }
    return 0;
}

}  // namespace

API& Get() { return g_api; }

bool IsResolved() { return g_api.resolved; }

bool Resolve() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_api.resolved) return true;

    auto resolve_one = [](const char* name, const std::vector<std::string>& pats) -> uintptr_t {
        auto addr = TryPatterns(pats);
        if (!addr) {
            Console::Warn(std::string("Luau API: ") + name + " not resolved");
        } else {
            Console::Info(std::string("Luau API: ") + name + " @ " + std::to_string(addr));
        }
        return addr;
    };

    g_api.pushnil = reinterpret_cast<void(*)(lua_State*)>(
        resolve_one("lua_pushnil", {
            "48 83 EC 28 48 8B 49 08 48 8B 49 ? 48 8B 41 08 48 8B 49 08",
        }));
    g_api.pushboolean = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_pushboolean", {
            "48 83 EC 28 48 8B 49 ? 44 8B 49 ? 85 C9 74 ? 8B 49",
        }));
    g_api.pushnumber = reinterpret_cast<void(*)(lua_State*, double)>(
        resolve_one("lua_pushnumber", {
            "48 8B 41 ? F2 0F 11 41 ? 48 8B 41 ? C3",
        }));
    g_api.pushstring = reinterpret_cast<void(*)(lua_State*, const char*)>(
        resolve_one("lua_pushstring", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B D9",
        }));
    g_api.pushcclosure = reinterpret_cast<void(*)(lua_State*, void*, int)>(
        resolve_one("lua_pushcclosure", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 30 48 8B DA",
        }));
    g_api.pushvalue = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_pushvalue", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9",
        }));
    g_api.pushlightuserdata = reinterpret_cast<void(*)(lua_State*, void*)>(
        resolve_one("lua_pushlightuserdata", {
            "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9 48 8B F2 48 85 D2",
        }));

    g_api.tolstring = reinterpret_cast<const char*(*)(lua_State*, int, size_t*)>(
        resolve_one("lua_tolstring", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 41 56 41 57 48 83 EC 20",
        }));
    g_api.type = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_type", {
            "85 D2 78 ? 8B 41 ? 3B D0 7E ? 48 8B 49 ? 0F B6 44 11",
        }));
    g_api.gettop = reinterpret_cast<int(*)(lua_State*)>(
        resolve_one("lua_gettop", {
            "48 8B 41 ? 48 8B 49 ? 48 29 C8 48 C1 F8 03 C3",
        }));
    g_api.settop = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_settop", {
            "85 D2 78 ? 8B 41 ? 3B D0 7E ? 89 51 ? 4C 8B 49 ? C3",
        }));

    g_api.setfield = reinterpret_cast<void(*)(lua_State*, int, const char*)>(
        resolve_one("lua_setfield", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B FA 48 8B D9",
        }));
    g_api.getfield = reinterpret_cast<void(*)(lua_State*, int, const char*)>(
        resolve_one("lua_getfield", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B EA 48 8B F9",
        }));
    g_api.setglobal = reinterpret_cast<void(*)(lua_State*, const char*)>(
        resolve_one("lua_setglobal", {
            "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B 41 ? 48 8B DA 48 8B F9",
        }));
    g_api.getglobal = reinterpret_cast<void(*)(lua_State*, const char*)>(
        resolve_one("lua_getglobal", {
            "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B 41 ? 48 8B DA 48 8B F1",
        }));

    g_api.loadbuffer = reinterpret_cast<int(*)(lua_State*, const char*, size_t, const char*)>(
        resolve_one("luaL_loadbuffer", {
            "48 8B C4 48 89 58 ? 48 89 68 ? 48 89 70 ? 48 89 78 ? 41 54 41 56 41 57",
            "40 53 48 83 EC 30 48 8B D9 48 8B 49 18",
        }));
    g_api.pcall = reinterpret_cast<int(*)(lua_State*, int, int, int)>(
        resolve_one("lua_pcall", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 30 41 8B D8",
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B EA",
        }));

    g_api.newthread = reinterpret_cast<lua_State*(*)(lua_State*)>(
        resolve_one("lua_newthread", {
            "48 89 5C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B DA",
        }));

    g_api.error = reinterpret_cast<int(*)(lua_State*)>(
        resolve_one("lua_error", {
            "48 83 EC 28 48 8B 49 ? 48 8B 49 ? E8 ? ? ? ? CC",
        }));

    // Stack query helpers that the rest of the executor depends on. These were
    // previously left null, which made GetBool/GetNumber silently fall back to
    // defaults and ClosureUtils::IsCClosure/IsLClosure/ListFiles/HttpRequest
    // misbehave. Patterns are build-specific; if one misses it just warns and
    // stays null (no worse than before), so adding them is strictly safer.
    g_api.toboolean = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_toboolean", {
            "48 85 C9 74 ? 48 8B 41 ? 80 3A 00 75 ? C3",
            "48 8B 41 ? 80 38 00 75 ? 31 C0 C3",
        }));
    g_api.tonumber = reinterpret_cast<double(*)(lua_State*, int)>(
        resolve_one("lua_tonumber", {
            "48 89 5C 24 ? 48 8B 41 ? F2 0F 10 05 ? ? ? ? F2 0F 11 5C 24",
            "48 8B 41 ? F2 0F 10 00 85 C0 7E ? C3",
        }));
    g_api.isstring = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_isstring", {
            "80 39 02 75 ? 80 39 04 74 ? C3",
            "48 8B 41 ? 80 38 02 74 ? C3",
        }));
    g_api.isnumber = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_isnumber", {
            "80 39 02 75 ? 80 39 04 74 ? C3",
            "48 8B 41 ? 80 38 04 74 ? C3",
        }));
    g_api.isclosure = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_isclosure", {
            "48 8B 41 ? 80 38 06 74 ? C3",
            "48 8B 41 ? 80 38 02 75 ? 80 38 06 74 ? C3",
        }));
    g_api.iscfunction = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_iscfunction", {
            "48 8B 41 ? 80 38 06 74 ? 31 C0 C3",
            "48 8B 41 ? 80 38 04 74 ? C3",
        }));

    // Table helpers used by ClosureUtils (ListFiles, HttpRequest, GetInstances).
    g_api.createtable = reinterpret_cast<void(*)(lua_State*, int, int)>(
        resolve_one("lua_createtable", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B FA",
            "48 83 EC 28 48 8B CA 48 85 C9 74 ? 48 8B 05 ? ? ? ? 48 8B 49 18",
        }));
    g_api.setmetatable = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_setmetatable", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9",
        }));
    g_api.rawset = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_rawset", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9",
        }));
    g_api.rawget = reinterpret_cast<void(*)(lua_State*, int)>(
        resolve_one("lua_rawget", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B EA",
        }));
    g_api.ref = reinterpret_cast<int(*)(lua_State*, int)>(
        resolve_one("lua_ref", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9",
        }));
    g_api.unref = reinterpret_cast<void(*)(lua_State*, int, int)>(
        resolve_one("lua_unref", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B F9",
        }));
    g_api.gc = reinterpret_cast<int(*)(lua_State*, int, int)>(
        resolve_one("lua_gc", {
            "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B D9",
        }));

    bool critical_ok =
        g_api.loadbuffer != nullptr &&
        g_api.pcall != nullptr &&
        g_api.settop != nullptr;

    g_api.resolved = critical_ok;

    if (!g_api.resolved) {
        Console::Error("Luau API: critical functions unresolved — executor cannot run scripts");
    }

    return g_api.resolved;
}

const char* GetString(lua_State* L, int idx, size_t* out_len) {
    if (!g_api.tolstring) return nullptr;
    return g_api.tolstring(L, idx, out_len);
}

std::string GetStringOrEmpty(lua_State* L, int idx) {
    size_t len = 0;
    const char* s = GetString(L, idx, &len);
    if (!s) return {};
    return std::string(s, len);
}

bool GetBool(lua_State* L, int idx, bool def) {
    if (!g_api.toboolean) return def;
    return g_api.toboolean(L, idx) != 0;
}

double GetNumber(lua_State* L, int idx, double def) {
    if (!g_api.tonumber) return def;
    return g_api.tonumber(L, idx);
}

int GetType(lua_State* L, int idx) {
    if (!g_api.type) return -1;
    return g_api.type(L, idx);
}

void PushNil(lua_State* L) {
    if (g_api.pushnil) g_api.pushnil(L);
}

void PushBool(lua_State* L, bool b) {
    if (g_api.pushboolean) g_api.pushboolean(L, b ? 1 : 0);
}

void PushNumber(lua_State* L, double n) {
    if (g_api.pushnumber) g_api.pushnumber(L, n);
}

void PushString(lua_State* L, const std::string& s) {
    if (g_api.pushstring) g_api.pushstring(L, s.c_str());
}

void PushCClosure(lua_State* L, int (*fn)(lua_State*), int nup) {
    if (g_api.pushcclosure) g_api.pushcclosure(L, reinterpret_cast<void*>(fn), nup);
}

bool Execute(lua_State* L, const std::string& source, const std::string& chunkname) {
    if (!g_api.resolved) {
        Console::Error("Cannot execute: Luau API not resolved");
        return false;
    }

    int top = g_api.gettop ? g_api.gettop(L) : 0;

    int load_status = g_api.loadbuffer(L, source.c_str(), source.size(), chunkname.c_str());
    if (load_status != 0) {
        size_t len = 0;
        const char* err = g_api.tolstring(L, -1, &len);
        Console::Error(std::string("compile error: ") + (err ? err : "?"));
        if (g_api.settop) g_api.settop(L, top);
        return false;
    }

    int call_status = g_api.pcall(L, 0, 0, 0);
    if (call_status != 0) {
        size_t len = 0;
        const char* err = g_api.tolstring(L, -1, &len);
        Console::Error(std::string("runtime error: ") + (err ? err : "?"));
        if (g_api.settop) g_api.settop(L, top);
        return false;
    }

    if (g_api.settop) g_api.settop(L, top);
    return true;
}

std::vector<ApiEntry> ApiReport() {
    std::vector<ApiEntry> out;
    auto add = [&](const char* name, void (*fn)()) {
        ApiEntry e;
        e.name = name;
        e.address = reinterpret_cast<uintptr_t>(fn);
        e.found = (fn != nullptr);
        out.push_back(e);
    };
    const API& a = g_api;
    add("lua_pushnil",           reinterpret_cast<void(*)()>(a.pushnil));
    add("lua_pushboolean",       reinterpret_cast<void(*)()>(a.pushboolean));
    add("lua_pushnumber",        reinterpret_cast<void(*)()>(a.pushnumber));
    add("lua_pushstring",        reinterpret_cast<void(*)()>(a.pushstring));
    add("lua_pushcclosure",      reinterpret_cast<void(*)()>(a.pushcclosure));
    add("lua_pushvalue",         reinterpret_cast<void(*)()>(a.pushvalue));
    add("lua_pushlightuserdata", reinterpret_cast<void(*)()>(a.pushlightuserdata));
    add("lua_tolstring",         reinterpret_cast<void(*)()>(a.tolstring));
    add("lua_type",              reinterpret_cast<void(*)()>(a.type));
    add("lua_gettop",            reinterpret_cast<void(*)()>(a.gettop));
    add("lua_settop",            reinterpret_cast<void(*)()>(a.settop));
    add("lua_isstring",          reinterpret_cast<void(*)()>(a.isstring));
    add("lua_isnumber",          reinterpret_cast<void(*)()>(a.isnumber));
    add("lua_tonumber",          reinterpret_cast<void(*)()>(a.tonumber));
    add("lua_toboolean",         reinterpret_cast<void(*)()>(a.toboolean));
    add("lua_isclosure",         reinterpret_cast<void(*)()>(a.isclosure));
    add("lua_iscfunction",       reinterpret_cast<void(*)()>(a.iscfunction));
    add("lua_setfield",          reinterpret_cast<void(*)()>(a.setfield));
    add("lua_getfield",          reinterpret_cast<void(*)()>(a.getfield));
    add("lua_setglobal",         reinterpret_cast<void(*)()>(a.setglobal));
    add("lua_getglobal",         reinterpret_cast<void(*)()>(a.getglobal));
    add("lua_createtable",       reinterpret_cast<void(*)()>(a.createtable));
    add("lua_setmetatable",      reinterpret_cast<void(*)()>(a.setmetatable));
    add("lua_rawset",            reinterpret_cast<void(*)()>(a.rawset));
    add("lua_rawget",            reinterpret_cast<void(*)()>(a.rawget));
    add("lua_ref",               reinterpret_cast<void(*)()>(a.ref));
    add("lua_unref",             reinterpret_cast<void(*)()>(a.unref));
    add("lua_loadbuffer",        reinterpret_cast<void(*)()>(a.loadbuffer));
    add("lua_pcall",             reinterpret_cast<void(*)()>(a.pcall));
    add("lua_newthread",         reinterpret_cast<void(*)()>(a.newthread));
    add("lua_error",             reinterpret_cast<void(*)()>(a.error));
    add("lua_gc",                reinterpret_cast<void(*)()>(a.gc));
    return out;
}

void Invalidate() {
    std::lock_guard<std::mutex> lock(g_mu);
    g_api = API{};
    g_api.resolved = false;
}

}  // namespace Luau
