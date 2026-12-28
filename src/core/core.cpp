#include "core/core.hpp"
#include "core/console.hpp"
#include "core/hooks.hpp"
#include "core/offsets.hpp"
#include "core/roblox.hpp"
#include "ipc/client.hpp"
#include "unc/environment.hpp"
#include "utils/config.hpp"

#include <chrono>
#include <thread>

namespace RobRush {

void Init() {
    // Config first: it decides whether the console window is opened at all
    // (enable_console=0 keeps the host process clean, logging still flows to
    // the ring buffer, the overlay and the EXE over IPC).
    Config::Load();
    if (Config::Get().enable_console) Console::Allocate();

    Console::Info("RobRush.dll loaded into Roblox");

    // Mirror console output + take commands from the EXE host (if open).
    IPC::StartClient();

    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    Console::Info("Locating ScriptContext...");
    auto sc = Roblox::FindScriptContext();
    if (sc) {
        Console::Info("ScriptContext resolved");
        Roblox::DeriveState(sc);
    } else {
        Console::Warn("ScriptContext not found (unsupported build?)");
    }

    Console::Info("Calibrating offsets for the running build...");
    if (Offsets::Scan()) {
        Console::Info("Offset calibration complete (execution ready)");
    } else {
        Console::Warn("Offset calibration incomplete — some functions limited");
    }

    Console::Info("Installing hooks...");
    if (!Hooks::InstallAll()) {
        Console::Error("Hook install failed; overlay will not appear");
        return;
    }
    Console::Info("Hooks installed");

    // Wait for the first luau_load to hand us a Lua state, then initialize
    // the UNC environment from OUR thread — never inside the hook (pushing
    // closures onto Roblox's stack mid-compilation corrupts it).
    Console::Info("Waiting for a Lua state (first script execution)...");
    for (int i = 0; i < 600; ++i) {
        if (Hooks::CapturedLuaState()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (uintptr_t L = Hooks::CapturedLuaState()) {
        Environment::Initialize(L);
        IPC::OnLuaStateCaptured();
    } else {
        Console::Warn("No Lua state captured yet — the environment will "
                      "initialize lazily on the first script execution");
    }

    Console::Info("RobRush core is ready");
    Console::Info("Use the overlay hotkey (config: overlay_hotkey) to toggle the overlay");
}

}  // namespace RobRush
