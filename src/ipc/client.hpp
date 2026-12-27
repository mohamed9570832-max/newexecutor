// IPC client — lives in RobRush.dll inside Roblox.
//
// Connects to the host pipe published by RobRush.exe, mirrors console output
// to the host, executes scripts sent by the EXE editor, and serves offsets
// reports for the diagnostics UI. The EXE does not have to be running; the
// client simply retries in the background until it appears.

#pragma once

#include <string>

namespace IPC {

// Start the background client (idempotent). Also installs the Console sink
// that mirrors every Info/Warn/Error line to the host.
void StartClient();

// Queue a message for the host. Thread-safe; drops silently when the pipe is
// down or the queue is saturated (logging must never block gameplay).
void SendToHost(const std::string& message);

bool IsConnected();

// Build and queue an OFFSETS report from the current Offsets state.
void SendOffsetsReport();

// Called once when the first Lua state has been captured, so a script that
// arrived before execution was possible can run now.
void OnLuaStateCaptured();

}  // namespace IPC
