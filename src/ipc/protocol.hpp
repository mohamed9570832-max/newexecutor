// IPC protocol shared by RobRush.exe (host) and RobRush.dll (client).
//
// Transport : named pipe  \\.\pipe\RobRushIPC  (byte mode, duplex)
// Framing   : [uint32 little-endian length][payload bytes]
// Payload   : "COMMAND\tfield\tfield..."  (UTF-8, may contain newlines)
//
// Messages:
//   DLL -> EXE
//     HELLO\t<version>          sent once after connecting
//     LOG\t<LEVEL>\t<line>      mirrored console output (INFO/WARN/ERROR)
//     STATUS\t<text>            one-line core status (shown in the EXE UI)
//     OFFSETS\t<report>         multi-line offsets report for the UI
//     PING
//   EXE -> DLL
//     EXEC\t<script>            execute Luau source in the injected core
//     REQOFFSETS                ask for a fresh offsets report
//     PING

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace IPC {

inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\RobRushIPC";

// Largest frame we will ever accept; anything above this is treated as a
// corrupted stream and dropped. 8 MB allows sizeable script sources.
inline constexpr uint32_t kMaxFrame = 8 * 1024 * 1024;

namespace Msg {
inline constexpr const char* kHello      = "HELLO";
inline constexpr const char* kLog        = "LOG";
inline constexpr const char* kStatus     = "STATUS";
inline constexpr const char* kOffsets    = "OFFSETS";
inline constexpr const char* kExec       = "EXEC";
inline constexpr const char* kReqOffsets = "REQOFFSETS";
inline constexpr const char* kPing       = "PING";
}  // namespace Msg

// Append one length-prefixed frame for `payload` to `out`.
inline void EncodeFrame(const std::string& payload, std::string& out) {
    uint32_t len = static_cast<uint32_t>(payload.size());
    char hdr[4];
    hdr[0] = static_cast<char>(len & 0xFFu);
    hdr[1] = static_cast<char>((len >> 8) & 0xFFu);
    hdr[2] = static_cast<char>((len >> 16) & 0xFFu);
    hdr[3] = static_cast<char>((len >> 24) & 0xFFu);
    out.append(hdr, 4);
    out.append(payload);
}

// Streaming decoder: feed raw pipe bytes in, pull complete frames out.
class Decoder {
public:
    void Feed(const char* data, size_t n) {
        buf_.append(data, n);
        for (;;) {
            if (buf_.size() < 4) return;
            uint32_t len = static_cast<uint8_t>(buf_[0]) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(buf_[1])) << 8) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(buf_[2])) << 16) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(buf_[3])) << 24);
            if (len > kMaxFrame) {
                // Corrupted stream — resync by dropping the buffer.
                buf_.clear();
                return;
            }
            if (buf_.size() < 4 + static_cast<size_t>(len)) return;
            frames_.emplace_back(buf_.substr(4, len));
            buf_.erase(0, 4 + static_cast<size_t>(len));
        }
    }

    // Move out all complete frames decoded so far.
    std::vector<std::string> Take() { return std::exchange(frames_, {}); }

private:
    std::string buf_;
    std::vector<std::string> frames_;
};

// Split "CMD\trest" into command and remainder (rest may be empty).
inline void SplitCommand(const std::string& msg, std::string& cmd, std::string& rest) {
    auto tab = msg.find('\t');
    if (tab == std::string::npos) {
        cmd.assign(msg);
        rest.clear();
    } else {
        cmd.assign(msg, 0, tab);
        rest.assign(msg, tab + 1, std::string::npos);
    }
}

// Write all of `data` to a byte-mode named pipe, looping over partial
// writes. WriteFile on a named pipe may return TRUE with a byte count smaller
// than requested (the pipe buffer is only 8 KB), so a single call would
// silently truncate large EXEC payloads and break the writer thread.
inline bool WritePipeAll(HANDLE pipe, const char* data, size_t size) {
    size_t total = 0;
    while (total < size) {
        DWORD chunk = static_cast<DWORD>(size - total);
        if (chunk > 0x10000) chunk = 0x10000;  // keep each call bounded
        DWORD written = 0;
        if (!WriteFile(pipe, data + total, chunk, &written, nullptr) ||
            written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

}  // namespace IPC
