#include "core/core.hpp"
#include "core/console.hpp"
#include "core/hooks.hpp"
#include "core/offsets.hpp"
#include "core/roblox.hpp"
#include "ipc/client.hpp"
#include "utils/config.hpp"

#include <chrono>
#include <thread>

namespace RobRush {

void Init() {
    Console::Allocate();
    Console::Info("RobRush.dll loaded into Roblox");

    Config::Load();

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

    Console::Info("Waiting for a Lua state (first script execution)...");
    Console::Info("Use the overlay hotkey (config: overlay_hotkey) to toggle the overlay");
}

}  // namespace RobRush
