#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <winternl.h>

#include <cstdint>

namespace Syscall {

// Resolve the SSN for an NT function by name (e.g. "NtAllocateVirtualMemory").
uint32_t GetSSN(const char* function_name);

// Invoke an NT system call via the direct stub in syscall.asm.
// Args 1-4 in registers, 5-11 on stack — matches the NT x64 syscall ABI.
// The stub uses a fixed 12-parameter layout (11 args + SSN), so unused
// trailing args are passed as nullptr.
uint64_t Invoke(uint32_t ssn,
                void* a1 = nullptr, void* a2 = nullptr, void* a3 = nullptr,
                void* a4 = nullptr, void* a5 = nullptr, void* a6 = nullptr,
                void* a7 = nullptr, void* a8 = nullptr, void* a9 = nullptr,
                void* a10 = nullptr, void* a11 = nullptr);

// Typed wrappers used by the injector.
NTSTATUS NtAllocateVirtualMemory(HANDLE process, PVOID* base, ULONG_PTR zero_bits,
                                 PSIZE_T size, ULONG allocation_type, ULONG protect);
NTSTATUS NtWriteVirtualMemory(HANDLE process, PVOID base, PVOID buffer,
                              SIZE_T size, PSIZE_T bytes_written);
NTSTATUS NtReadVirtualMemory(HANDLE process, PVOID base, PVOID buffer,
                             SIZE_T size, PSIZE_T bytes_read);
NTSTATUS NtQueryInformationProcess(HANDLE process, LONG class_id,
                                   PVOID info, SIZE_T info_size,
                                   PSIZE_T return_length);
NTSTATUS NtProtectVirtualMemory(HANDLE process, PVOID* base, PSIZE_T size,
                                ULONG new_protect, PULONG old_protect);
NTSTATUS NtFreeVirtualMemory(HANDLE process, PVOID* base, PSIZE_T size, ULONG free_type);
NTSTATUS NtCreateThreadEx(PHANDLE thread, ACCESS_MASK access, PVOID obj_attr,
                          HANDLE process, PVOID start, PVOID arg,
                          ULONG flags, SIZE_T stack_zero, SIZE_T stack_size,
                          SIZE_T param_size, PVOID param);

}  // namespace Syscall
