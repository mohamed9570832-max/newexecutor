#include "injector/process.hpp"

#include <TlHelp32.h>
#include <Psapi.h>

namespace Process {

DWORD FindByName(const wchar_t* exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

HANDLE Open(DWORD pid) {
    // Request only the rights the manual mapper actually uses. Asking for
    // PROCESS_ALL_ACCESS makes OpenProcess fail against protected/heavily
    // restricted targets (e.g. Hyperion) even when the rights we need would
    // have been granted.
    constexpr DWORD kAccess =
        PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_READ |
        PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION | SYNCHRONIZE;
    return OpenProcess(kAccess, FALSE, pid);
}

void Close(HANDLE h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

uintptr_t GetModuleBase(HANDLE hProcess, const wchar_t* module_name) {
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModulesEx(hProcess, mods, sizeof(mods), &needed, LIST_MODULES_ALL)) {
        return 0;
    }
    DWORD count = needed / sizeof(HMODULE);
    for (DWORD i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH];
        if (GetModuleBaseNameW(hProcess, mods[i], name, MAX_PATH) == 0) continue;
        if (_wcsicmp(name, module_name) == 0) {
            return reinterpret_cast<uintptr_t>(mods[i]);
        }
    }
    return 0;
}

}  // namespace Process
