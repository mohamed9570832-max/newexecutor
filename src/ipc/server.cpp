// IPC server implementation (RobRush.exe side). See server.hpp + protocol.hpp.

#include "ipc/server.hpp"

#include "ipc/protocol.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace IPC {

namespace {

constexpr size_t kMaxQueued = 256;

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_out;
HANDLE g_pipe = nullptr;
bool g_connected = false;
bool g_stop = false;
bool g_started = false;
void (*g_handler)(const std::string&) = nullptr;

void PushOut(std::string msg) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_out.size() >= kMaxQueued) g_out.pop_front();
        g_out.push_back(std::move(msg));
    }
    g_cv.notify_one();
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
        for (auto& frame : dec.Take()) {
            if (g_handler) {
                try {
                    g_handler(frame);
                } catch (...) {
                    // a bad message must never take the GUI process down
                }
            }
        }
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

void ServerThread() {
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(
            kPipeName,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,      // single instance; the DLL reconnects when it frees up
            8192,   // out buffer
            8192,   // in buffer
            0, nullptr);

        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(2000);
            continue;
        }

        BOOL ok = ConnectNamedPipe(pipe, nullptr);
        if (!ok && GetLastError() == ERROR_PIPE_CONNECTED) ok = TRUE;
        if (!ok) {
            CloseHandle(pipe);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_stop = false;
            g_pipe = pipe;
            g_connected = true;
        }

        std::thread writer(WriterThread, pipe);
        writer.detach();

        ReaderThread(pipe);

        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_connected = false;
            g_pipe = nullptr;
            g_stop = true;
        }
        g_cv.notify_all();  // wake the writer so it can exit cleanly
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
}

}  // namespace

void StartServer() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_started) return;
    g_started = true;
    std::thread(ServerThread).detach();
}

void SendToDll(const std::string& message) { PushOut(message); }

bool IsConnected() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_connected;
}

void SetHandler(void (*fn)(const std::string& message)) { g_handler = fn; }

}  // namespace IPC
