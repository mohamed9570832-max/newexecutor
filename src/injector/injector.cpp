#include "injector/injector.hpp"
#include "injector/syscall.hpp"

#include <Psapi.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include <spdlog/spdlog.h>

namespace Injector {

namespace {

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    auto size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    f.read(reinterpret_cast<char*>(buf.data()), size);
    return buf;
}

struct PEInfo {
    IMAGE_NT_HEADERS64* nt = nullptr;
    IMAGE_SECTION_HEADER* sections = nullptr;
    size_t size_of_image = 0;
    uintptr_t preferred_base = 0;
    bool has_reloc = false;
};

PEInfo ParsePE(std::vector<uint8_t>& bytes) {
    PEInfo info{};
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(bytes.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return info;
    info.nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(bytes.data() + dos->e_lfanew);
    if (info.nt->Signature != IMAGE_NT_SIGNATURE) return info;

    info.sections = IMAGE_FIRST_SECTION(info.nt);
    info.size_of_image = info.nt->OptionalHeader.SizeOfImage;
    info.preferred_base = info.nt->OptionalHeader.ImageBase;
    info.has_reloc = info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size != 0;
    return info;
}

uint32_t RvaToRaw(PEInfo& info, uint32_t rva) {
    for (WORD i = 0; i < info.nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = info.sections[i];
        if (rva >= s.VirtualAddress && rva < s.VirtualAddress + s.Misc.VirtualSize) {
            return rva - s.VirtualAddress + s.PointerToRawData;
        }
    }
    return 0;
}

// Resolve a function in the TARGET's module by parsing its export table with
// ReadProcessMemory. We must not reuse our own process's resolved addresses:
// anti-tamper (Hyperion) re-randomizes system DLL bases per process.
uintptr_t ResolveRemoteExport(HANDLE hProcess, uintptr_t mod_base,
                              const char* func_name) {
    if (!mod_base) return 0;

    auto read = [&](void* dst, uintptr_t addr, size_t n) {
        SIZE_T got = 0;
        return ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(addr), dst,
                                 n, &got) && got == n;
    };
    auto rva_read = [&](void* dst, uintptr_t rva, size_t n) {
        return read(dst, mod_base + rva, n);
    };

    IMAGE_DOS_HEADER dos{};
    if (!rva_read(&dos, 0, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    IMAGE_NT_HEADERS64 nt{};
    if (!rva_read(&nt, dos.e_lfanew, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE)
        return 0;

    const auto& exp_dir =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!exp_dir.Size) return 0;

    IMAGE_EXPORT_DIRECTORY exp{};
    if (!rva_read(&exp, exp_dir.VirtualAddress, sizeof(exp))) return 0;
    if (!exp.NumberOfNames || !exp.AddressOfNames) return 0;

    std::vector<DWORD> names(exp.NumberOfNames);
    if (!rva_read(names.data(), exp.AddressOfNames,
                  names.size() * sizeof(DWORD)))
        return 0;
    std::vector<WORD> ords(exp.NumberOfNames);
    if (!rva_read(ords.data(), exp.AddressOfNameOrdinals,
                  ords.size() * sizeof(WORD)))
        return 0;
    std::vector<DWORD> funcs(exp.NumberOfFunctions);
    if (!rva_read(funcs.data(), exp.AddressOfFunctions,
                  funcs.size() * sizeof(DWORD)))
        return 0;

    for (size_t i = 0; i < names.size(); ++i) {
        char name[64] = {0};
        if (!rva_read(name, names[i], sizeof(name) - 1)) continue;
        if (std::strcmp(name, func_name) != 0) continue;
        WORD ordinal = ords[i];
        if (ordinal >= funcs.size()) return 0;
        return mod_base + funcs[ordinal];
    }
    return 0;
}

}  // namespace

bool ManualMap(HANDLE hProcess, const std::filesystem::path& dll_path) {
    auto bytes = ReadFileBytes(dll_path);
    if (bytes.empty()) {
        spdlog::error("Could not read DLL: {}", dll_path.string());
        return false;
    }

    auto info = ParsePE(bytes);
    if (!info.nt) {
        spdlog::error("Invalid PE image");
        return false;
    }

    spdlog::info("Mapping image: size=0x{:x} base=0x{:x}",
                 info.size_of_image, info.preferred_base);

    // Phase 1: Allocate remote memory.
    // One extra page after the image holds the entry stub (Phase 7).
    PVOID remote_base = nullptr;
    SIZE_T region_size = info.size_of_image + 0x1000;
    NTSTATUS status = Syscall::NtAllocateVirtualMemory(
        hProcess, &remote_base, 0, &region_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (status != 0 || !remote_base) {
        spdlog::error("NtAllocateVirtualMemory failed: 0x{:x}", status);
        return false;
    }
    spdlog::info("Allocated at 0x{:p}", remote_base);

    // Phase 2: Copy PE headers
    SIZE_T written = 0;
    status = Syscall::NtWriteVirtualMemory(
        hProcess, remote_base, bytes.data(),
        info.nt->OptionalHeader.SizeOfHeaders, &written);
    if (status != 0) {
        spdlog::error("Header write failed: 0x{:x}", status);
        return false;
    }

    // Phase 3: Copy each section
    for (WORD i = 0; i < info.nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = info.sections[i];
        if (!s.SizeOfRawData) continue;

        auto dst = reinterpret_cast<uint8_t*>(remote_base) + s.VirtualAddress;
        auto src = bytes.data() + s.PointerToRawData;

        status = Syscall::NtWriteVirtualMemory(
            hProcess, dst, const_cast<uint8_t*>(src),
            s.SizeOfRawData, &written);
        if (status != 0) {
            spdlog::error("Section copy failed: 0x{:x}", status);
            return false;
        }
    }
    spdlog::info("Copied {} sections", info.nt->FileHeader.NumberOfSections);

    // Phase 4: Apply relocations
    auto delta = reinterpret_cast<intptr_t>(remote_base) -
                 static_cast<intptr_t>(info.preferred_base);
    if (delta != 0 && info.has_reloc) {
        auto& rel_dir = info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        auto rel_base = reinterpret_cast<uint8_t*>(remote_base) + rel_dir.VirtualAddress;
        auto rel_end  = rel_base + rel_dir.Size;

        for (auto p = rel_base; p < rel_end; ) {
            auto* block = reinterpret_cast<IMAGE_BASE_RELOCATION*>(p);
            auto count = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
            auto* entries = reinterpret_cast<WORD*>(block + 1);
            auto block_dst = reinterpret_cast<uint8_t*>(remote_base) + block->VirtualAddress;

            for (WORD i = 0; i < count; ++i) {
                WORD type = entries[i] >> 12;
                WORD offset = entries[i] & 0xFFF;
                auto where = block_dst + offset;

                if (type == IMAGE_REL_BASED_DIR64) {
                    uint64_t val = 0;
                    ReadProcessMemory(hProcess, where, &val, sizeof(val), nullptr);
                    val += delta;
                    WriteProcessMemory(hProcess, where, &val, sizeof(val), nullptr);
                } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                    uint32_t val = 0;
                    ReadProcessMemory(hProcess, where, &val, sizeof(val), nullptr);
                    val += static_cast<uint32_t>(delta);
                    WriteProcessMemory(hProcess, where, &val, sizeof(val), nullptr);
                }
            }
            p += block->SizeOfBlock;
        }
        spdlog::info("Applied relocations (delta: 0x{:x})", delta);
    } else {
        spdlog::info("Relocations skipped (delta=0 or no reloc dir)");
    }

    // Phase 5: Resolve imports
    {
        auto& imp_dir = info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imp_dir.Size) {
            uint32_t rva = imp_dir.VirtualAddress;
            int resolved = 0;
            while (true) {
                auto raw = RvaToRaw(info, rva);
                if (!raw) break;
                auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(bytes.data() + raw);
                if (!desc->Name) break;

                auto name_raw = RvaToRaw(info, desc->Name);
                const char* dll_name = reinterpret_cast<const char*>(bytes.data() + name_raw);
                HMODULE local_mod = LoadLibraryA(dll_name);
                if (!local_mod) {
                    spdlog::error("Cannot load {}", dll_name);
                    return false;
                }

                auto thunk_rva = desc->FirstThunk;
                while (true) {
                    auto thunk_raw = RvaToRaw(info, thunk_rva);
                    if (!thunk_raw) break;
                    auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(bytes.data() + thunk_raw);
                    if (!thunk->u1.Function) break;

                    auto func_raw = RvaToRaw(info, static_cast<uint32_t>(thunk->u1.AddressOfData));
                    auto* hint = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(bytes.data() + func_raw);
                    const char* func_name = reinterpret_cast<const char*>(hint->Name);

                    uintptr_t func_addr = reinterpret_cast<uintptr_t>(
                        GetProcAddress(local_mod, func_name));
                    if (!func_addr) {
                        spdlog::error("Unresolved: {}!{}", dll_name, func_name);
                        return false;
                    }

                    auto remote_thunk = reinterpret_cast<uint8_t*>(remote_base) + thunk_rva;
                    WriteProcessMemory(hProcess, remote_thunk, &func_addr, sizeof(func_addr), nullptr);
                    ++resolved;

                    thunk_rva += sizeof(IMAGE_THUNK_DATA64);
                }
                rva += sizeof(IMAGE_IMPORT_DESCRIPTOR);
            }
            spdlog::info("Imports resolved ({} functions)", resolved);
        }
    }

    // Phase 6: Reprotect sections
    for (WORD i = 0; i < info.nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = info.sections[i];
        DWORD prot = PAGE_READONLY;
        if (s.Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            prot = (s.Characteristics & IMAGE_SCN_MEM_WRITE)
                ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
        } else if (s.Characteristics & IMAGE_SCN_MEM_WRITE) {
            prot = PAGE_READWRITE;
        } else if (s.Characteristics & IMAGE_SCN_MEM_READ) {
            prot = PAGE_READONLY;
        }

        auto dst = reinterpret_cast<uint8_t*>(remote_base) + s.VirtualAddress;
        SIZE_T sz = s.Misc.VirtualSize;
        ULONG old = 0;
        Syscall::NtProtectVirtualMemory(hProcess, reinterpret_cast<PVOID*>(&dst), &sz, prot, &old);
    }
    spdlog::info("Sections reprotected");

    // Phase 7: run the entry point on a NEW thread.
    //
    // Hijacking an existing thread by repointing RIP at the entry is fatal:
    // _DllMainCRTStartup eventually returns and pops a bogus return address
    // off the hijacked thread's stack, crashing the host process instantly.
    // Instead, a small stub is written into a scratch page right after the
    // image; a fresh thread (NtCreateThreadEx) starts there, calls the entry
    // with the correct arguments, and terminates itself.
    if (!info.nt->OptionalHeader.AddressOfEntryPoint) {
        spdlog::error("No entry point");
        return false;
    }
    auto entry = reinterpret_cast<uintptr_t>(remote_base) +
                 info.nt->OptionalHeader.AddressOfEntryPoint;
    spdlog::info("Entry point at 0x{:X}", entry);

    // Find kernel32.dll inside the TARGET process.
    uintptr_t remote_k32 = 0;
    {
        HMODULE hMods[1024];
        DWORD cbNeeded = 0;
        if (EnumProcessModules(hProcess, hMods, sizeof(hMods), &cbNeeded)) {
            for (unsigned int i = 0; i < (cbNeeded / sizeof(HMODULE)); ++i) {
                wchar_t name[MAX_PATH];
                if (GetModuleBaseNameW(hProcess, hMods[i], name, MAX_PATH) &&
                    _wcsicmp(name, L"kernel32.dll") == 0) {
                    remote_k32 = reinterpret_cast<uintptr_t>(hMods[i]);
                    break;
                }
            }
        }
    }
    if (!remote_k32) {
        spdlog::error("Could not locate kernel32.dll in the target");
        return false;
    }

    uintptr_t exit_thread = ResolveRemoteExport(hProcess, remote_k32, "ExitThread");
    if (!exit_thread) {
        // Fallback: our own kernel32 (same boot => normally the same base).
        exit_thread = reinterpret_cast<uintptr_t>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ExitThread"));
    }
    if (!exit_thread) {
        spdlog::error("Could not resolve ExitThread");
        return false;
    }
    spdlog::info("kernel32!ExitThread in target: 0x{:X}", exit_thread);

    // Scratch page right after the mapped image (still RWX from allocation).
    auto stub_addr = reinterpret_cast<uint8_t*>(remote_base) + info.size_of_image;

    uint8_t stub[64];
    size_t stub_len = 0;
    auto put = [&stub, &stub_len](const void* data, size_t n) {
        std::memcpy(stub + stub_len, data, n);
        stub_len += n;
    };

    static const uint8_t kMovRcxImm64[] = {0x48, 0xB9};
    static const uint8_t kMovRdx1[]     = {0x48, 0xC7, 0xC2, 0x01, 0x00, 0x00, 0x00};
    static const uint8_t kXorR8[]       = {0x4D, 0x31, 0xC0};
    static const uint8_t kMovRaxImm64[] = {0x48, 0xB8};
    static const uint8_t kSubRsp28[]    = {0x48, 0x83, 0xEC, 0x28};
    static const uint8_t kCallRax[]     = {0x48, 0xFF, 0xD0};
    static const uint8_t kAddRsp28[]    = {0x48, 0x83, 0xC4, 0x28};
    static const uint8_t kXorEcx[]      = {0x31, 0xC9};
    static const uint8_t kJmpRax[]      = {0x48, 0xFF, 0xE0};

    uint64_t hmod64  = reinterpret_cast<uint64_t>(remote_base);
    uint64_t entry64 = static_cast<uint64_t>(entry);
    uint64_t exit64  = static_cast<uint64_t>(exit_thread);

    put(kMovRcxImm64, 3); put(&hmod64, 8);   // mov rcx, hModule
    put(kMovRdx1, 7);                        // mov rdx, DLL_PROCESS_ATTACH
    put(kXorR8, 3);                          // xor r8, r8   (lpvReserved)
    put(kMovRaxImm64, 2); put(&entry64, 8);  // mov rax, entry
    put(kSubRsp28, 4);                       // sub rsp, 0x28 (shadow space)
    put(kCallRax, 3);                        // call rax
    put(kAddRsp28, 4);                       // add rsp, 0x28
    put(kXorEcx, 2);                         // xor ecx, ecx (exit code)
    put(kMovRaxImm64, 2); put(&exit64, 8);   // mov rax, ExitThread
    put(kJmpRax, 3);                         // jmp rax (thread exits)

    status = Syscall::NtWriteVirtualMemory(hProcess, stub_addr, stub, stub_len,
                                           &written);
    if (status != 0) {
        spdlog::error("Stub write failed: 0x{:x}", status);
        return false;
    }

    HANDLE hThread = nullptr;
    status = Syscall::NtCreateThreadEx(&hThread, THREAD_ALL_ACCESS, nullptr,
                                       hProcess, stub_addr, nullptr, 0, 0, 0,
                                       0, nullptr);
    if (status != 0 || !hThread) {
        spdlog::error("NtCreateThreadEx failed: 0x{:x}", status);
        return false;
    }
    spdlog::info("Entry thread created — DllMain is running");

    // The entry returns once DllMain has spawned the init thread, so the
    // thread exits and the handle signals. A crash inside DllMain also
    // terminates the thread — either way we do not hang forever.
    WaitForSingleObject(hThread, 10000);
    CloseHandle(hThread);
    return true;
}

}  // namespace Injector
