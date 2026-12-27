// IPC server — lives in RobRush.exe (the GUI host).
//
// Publishes \\.\pipe\RobRushIPC and accepts the injected RobRush.dll as a
// client. Messages from the DLL are forwarded to the handler installed by the
// GUI (called on the server's reader thread — the UI marshals as needed).

#pragma once

#include <string>

namespace IPC {

// Start the background accept loop (idempotent).
void StartServer();

// Queue a message for the DLL. Thread-safe; drops when no client is attached.
void SendToDll(const std::string& message);

bool IsConnected();

// Message handler invoked for every DLL message (reader thread).
void SetHandler(void (*fn)(const std::string& message));

}  // namespace IPC
