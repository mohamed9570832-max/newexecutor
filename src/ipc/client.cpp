// IPC client implementation (RobRush.dll side). See client.hpp + protocol.hpp.

#include "ipc/client.hpp"

#include "core/console.hpp"
#include "core/hooks.hpp"
#include "core/offsets.hpp"
#include "ipc/protocol.hpp"
#include "unc/environment.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#ifndef ROBRUSH_VERSION
#define ROBRUSH_VERSION "dev"
#endif

namespace IPC {

namespace {

constexpr size_t kMaxQueued = 256;

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_out;
HANDLE g_pipe = nullptr;
bool g_connected = false;
bool g_stop = false;
std::string g_pending_exec;

void PushOut(std::string msg) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_out.size() >= kMaxQueued) g_out.pop_front();
        g_out.push_back(std::move(msg));
    }
    g_cv.notify_one();
}

// Mirror console lines to the host. Must never log or block.
void ConsoleSinkForward(const std::string& tag, const std::string& line) {
    const char* level = "LOG";
    if (tag == "[+]") level = "INFO";
    else if (tag == "[!]") level = "WARN";
    else if (tag == "[-]") level = "ERROR";
    PushOut(std::string(Msg::kLog) + '\t' + level + '\t' + line);
}

std::string BuildOffsetsReport() {
    std::string report;
    for (const auto& e : Offsets::Report()) {
        char line[256];
        if (e.found) {
            if (e.is_rva)
                snprintf(line, sizeof(line), "FOUND  %-28s %-8s RVA 0x%llx",
                         e.name.c_str(), e.category.c_str(),
                         static_cast<unsigned long long>(e.value));
            else
                snprintf(line, sizeof(line), "FOUND  %-28s %-8s field 0x%llx",
                         e.name.c_str(), e.category.c_str(),
                         static_cast<unsigned long long>(e.value));
        } else {
            snprintf(line, sizeof(line), "UNKNOWN %-27s %-8s not calibrated on this build",
                     e.name.c_str(), e.category.c_str());
        }
        report += line;
        report += '\n';
    }
    report += "build=";
    report += Offsets::BuildVersion();
    report += " ready=";
    report += Offsets::IsExecutionReady() ? "yes" : "no";
    return report;
}

void RunScript(const std::string& source) {
    try {
        Environment::ExecuteString(source, "ipc");
    } catch (const std::exception& e) {
        Console::Error(std::string("Script execution error: ") + e.what());
    } catch (...) {
        Console::Error("Script execution failed with an unknown error");
    }
}

void Dispatch(const std::string& msg) {
    // Never let a malformed/exceptional message kill Roblox.
    try {
        std::string cmd, rest;
        SplitCommand(msg, cmd, rest);

        if (cmd == Msg::kExec) {
            if (rest.empty()) return;
            if (Hooks::CapturedLuaState() != 0) {
                std::thread(RunScript, rest).detach();
            } else {
                std::lock_guard<std::mutex> lock(g_mu);
                if (g_pending_exec.size() + rest.size() > 4 * 1024 * 1024) {
                    g_pending_exec = rest;  // keep only the newest
                } else if (!g_pending_exec.empty()) {
                    g_pending_exec += "\n" + rest;
                } else {
                    g_pending_exec = rest;
                }
                PushOut(std::string(Msg::kLog) +
                        "\tWARN\tNo Lua state yet — script queued until the game runs one");
            }

        } else if (cmd == Msg::kReqOffsets) {
            PushOut(std::string(Msg::kOffsets) + '\t' + BuildOffsetsReport());

        } else if (cmd == Msg::kPing) {
            PushOut(Msg::kPing);
        }
    } catch (...) {
        // swallow: logging must stay non-fatal
    }
}

void ReaderThread(HANDLE pipe) {
    Decoder dec;
    char buf[4096];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail == 0) {
            Sleep(50);
            continue;
        }
        DWORD n = 0;
        if (!ReadFile(pipe, buf, sizeof(buf), &n, nullptr) || n == 0) break;
        dec.Feed(buf, n);
        for (auto& frame : dec.Take()) Dispatch(frame);
    }
}

void WriterThread(HANDLE pipe) {
    std::string batch;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_mu);
            g_cv.wait(lock, [] { return !g_out.empty() || g_stop; });
            if (g_stop && g_out.empty()) return;
            batch.clear();
            while (!g_out.empty()) {
                EncodeFrame(g_out.front(), batch);
                g_out.pop_front();
            }
        }
        if (!WritePipeAll(pipe, batch.data(), batch.size())) {
            break;  // pipe broke; the reader notices too and tears down
        }
    }
}

void ClientThread() {
    for (;;) {
        HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            // Host not running (or pipe busy). The EXE does not have to be
            // open; wait and retry for the lifetime of the process.
            if (GetLastError() == ERROR_PIPE_BUSY) {
                WaitNamedPipeW(kPipeName, 1500);
            } else {
                Sleep(2500);
            }
            continue;
        }

        DWORD mode = PIPE_READMODE_BYTE;
        SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_stop = false;
            g_pipe = pipe;
            g_connected = true;
        }

        PushOut(std::string(Msg::kHello) + '\t' + ROBRUSH_VERSION);

        std::thread writer(WriterThread, pipe);
        writer.detach();

        ReaderThread(pipe);  // blocks until the pipe breaks

        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_connected = false;
            g_pipe = nullptr;
            g_stop = true;
        }
        g_cv.notify_all();  // wake the writer so it can exit cleanly
        CloseHandle(pipe);
        Sleep(2500);  // brief pause before reconnecting
    }
}

}  // namespace

void StartClient() {
    Console::SetSink(ConsoleSinkForward);
    std::thread(ClientThread).detach();
}

void SendToHost(const std::string& message) { PushOut(message); }

bool IsConnected() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_connected;
}

void SendOffsetsReport() {
    PushOut(std::string(Msg::kOffsets) + '\t' + BuildOffsetsReport());
}

void OnLuaStateCaptured() {
    std::string queued;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        queued = std::move(g_pending_exec);
        g_pending_exec.clear();
    }
    if (!queued.empty()) {
        Console::Info("Executing script queued by the host");
        std::thread(RunScript, queued).detach();
    }

}

}  // namespace IPC
