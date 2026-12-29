#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <filesystem>

namespace Injector {

// Manual-map a DLL from disk into the target process.
// - Uses NtAllocateVirtualMemory / NtWriteVirtualMemory / NtProtectVirtualMemory
//   via the direct syscall layer.
// - Resolves imports itself (kernel32/user32/ntdll only).
// - Handles base relocations.
// - Calls the DLL's entry point on a new thread.
// - Registers the mapped image in the target PEB->Ldr (best-effort; skipped
//   safely if the target's module lists cannot be validated).
bool ManualMap(HANDLE hProcess, const std::filesystem::path& dll_path);

}  // namespace Injector
