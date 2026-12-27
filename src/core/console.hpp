#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <string>

namespace Console {
void Allocate();
void Log(const std::string& line);
void Info(const std::string& line);
void Warn(const std::string& line);
void Error(const std::string& line);
std::string Snapshot();
void Clear();

// Optional mirror for every log line (tag is "[+]", "[!]", "[-]" or "").
// The sink must never log or block — it runs inline on the calling thread.
using Sink = void (*)(const std::string& tag, const std::string& line);
void SetSink(Sink sink);
}
