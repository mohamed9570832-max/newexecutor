#include "core/roblox.hpp"
#include "core/console.hpp"
#include "core/offset_profiles.hpp"
#include "core/offset_scanner.hpp"
#include "utils/memory.hpp"

#include <string>

namespace Roblox {

uintptr_t g_base = 0;
uintptr_t g_script_context = 0;
uintptr_t g_task_scheduler = 0;
uintptr_t g_datamodel = 0;
uintptr_t g_lua_state = 0;

uintptr_t FindScriptContext() {
    g_base = Mem::ModuleBase(L"RobloxPlayerBeta.exe");
    if (!g_base) {
        Console::Error("RobloxPlayerBeta.exe not loaded in this process");
        return 0;
    }

    // ScanForScriptContext already resolves the RIP-relative load and returns
    // the global's address (not the instruction address).
    g_script_context = OffsetScanner::ScanForScriptContext();
    if (!g_script_context) {
        Console::Error("ScriptContext pattern scan failed (unsupported build?)");
        return 0;
    }
    Console::Info("ScriptContext: found");
    return g_script_context;
}

uintptr_t GetDataModel(uintptr_t script_context) {
    auto off = OffsetScanner::ScriptContextDataModelOffset();
    if (!off) return 0;

    uintptr_t dm = 0;
    Mem::Read(script_context + off, dm);
    return dm;
}

// Profile path: when the pattern for ScriptContext->DataModel breaks on a new
// build, a matching dump profile provides FakeDataModel::Pointer (an RVA into
// the module holding the global fake-DataModel pointer) and the RealDataModel
// field offset — reaching the live DataModel without any pattern.
uintptr_t GetDataModelFromProfile() {
    OffsetProfiles::LoadProfiles();
    if (!OffsetProfiles::HasActiveProfile() || !g_base) return 0;

    uintptr_t rva = OffsetProfiles::Get("FakeDataModel", "Pointer");
    uintptr_t real_off = OffsetProfiles::Get("FakeDataModel", "RealDataModel");
    if (!rva || !real_off) return 0;

    uintptr_t fake = 0;
    if (!Mem::Read(g_base + rva, fake) || !fake) {
        Console::Warn("Profile: FakeDataModel pointer is null");
        return 0;
    }

    uintptr_t dm = 0;
    if (!Mem::Read(fake + real_off, dm) || !dm) {
        Console::Warn("Profile: RealDataModel pointer is null");
        return 0;
    }
    return dm;
}

bool DeriveState(uintptr_t script_context) {
    g_base = Mem::ModuleBase(L"RobloxPlayerBeta.exe");

    if (script_context) {
        g_script_context = script_context;
        g_task_scheduler = OffsetScanner::ScanForTaskScheduler();
        g_datamodel = GetDataModel(script_context);
        if (g_datamodel) {
            Console::Info("DataModel: derived from ScriptContext");
            return true;
        }
        Console::Warn("DataModel derivation from ScriptContext failed");
    }

    // Fall back to the dump profile (works even when ScriptContext itself
    // could not be pattern-scanned).
    g_datamodel = GetDataModelFromProfile();
    if (g_datamodel) {
        Console::Info("DataModel: resolved via dump profile (FakeDataModel)");
        return true;
    }
    Console::Warn("DataModel: unavailable on this build (reflection limited)");
    return false;
}

uintptr_t AcquireLuaState() {
    auto list_off = OffsetScanner::ScriptsRunningListOffset();
    if (!list_off || !g_script_context) return 0;

    uintptr_t list = 0;
    Mem::Read(g_script_context + list_off, list);
    if (!list) return 0;

    uintptr_t entry = 0;
    Mem::Read(list, entry);
    if (!entry) return 0;

    uintptr_t L = 0;
    Mem::Read(entry, L);
    return L;
}

uintptr_t GameDataModel() { return g_datamodel; }

}  // namespace Roblox
