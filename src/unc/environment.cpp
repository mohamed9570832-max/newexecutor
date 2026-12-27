#include "unc/environment.hpp"
#include "core/console.hpp"
#include "core/hooks.hpp"
#include "unc/lua.hpp"
#include "unc/unc_functions.hpp"

#include <mutex>

namespace Environment {

namespace {

std::mutex g_env_mu;
bool g_registered = false;

// Register the UNC surface exactly once, from whichever thread gets there
// first (the core init thread after capture, or lazily on the first
// ExecuteString). Serializes against concurrent script execution.
bool EnsureRegistered(uintptr_t lua_state) {
    std::lock_guard<std::mutex> lock(g_env_mu);
    if (g_registered) return true;
    if (!Luau::Resolve()) {
        Console::Error("Luau API resolution failed — scripts will not execute");
        Console::Error("Add patterns to src/unc/lua_api.cpp for your Roblox build");
        return false;
    }
    UnC::RegisterAllFunctions(reinterpret_cast<lua_State*>(lua_state));
    g_registered = true;
    Console::Info("UNC environment ready");
    return true;
}

}  // namespace

void Initialize(uintptr_t lua_state) {
    Console::Info("Initializing UNC environment");
    EnsureRegistered(lua_state);
}

bool ExecuteString(const std::string& source, const std::string& chunkname) {
    auto L = Hooks::CapturedLuaState();
    if (!L) {
        Console::Warn("ExecuteString: no Lua state captured yet");
        return false;
    }
    if (!EnsureRegistered(L)) return false;
    UnC::ExecuteScript(source, chunkname);
    return true;
}

}  // namespace Environment
