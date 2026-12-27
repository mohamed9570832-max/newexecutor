#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <cstdint>

namespace Process {
DWORD FindByName(const wchar_t* exe_name);
HANDLE Open(DWORD pid);
void Close(HANDLE h);
uintptr_t GetModuleBase(HANDLE hProcess, const wchar_t* module_name);
}
