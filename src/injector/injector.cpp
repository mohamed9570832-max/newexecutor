#include "injector/injector.hpp"
#include "injector/process.hpp"
#include "injector/syscall.hpp"

#include <Psapi.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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
    uint8_t* image_end = nullptr;  // one past the last mapped byte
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
    info.image_end = bytes.data() + bytes.size();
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

uintptr_t ResolveRemoteExport(HANDLE hProcess, uintptr_t mod_base,
                              const char* func_name, uint16_t ordinal = 0);

std::wstring AsciiToWide(const char* s) {
    if (!s) return {};
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, out.data(), n);
    return out;
}

// Find a module that is already loaded in the target. Module bases are
// process-specific, so we must never resolve imports from the injector's own
// process: anti-tamper/ASLR can relocate the same DLL differently.
uintptr_t FindRemoteModule(HANDLE hProcess, const char* module_name) {
    auto wide = AsciiToWide(module_name);
    if (wide.empty()) return 0;
    return Process::GetModuleBase(hProcess, wide.c_str());
}

// Load a missing import dependency inside the TARGET by calling kernel32!
// LoadLibraryA on a fresh remote thread. Import names are bare module names,
// so the loader's default search path is exactly what we want.
uintptr_t LoadRemoteModule(HANDLE hProcess, const char* module_name) {
    auto wide = AsciiToWide(module_name);
    if (wide.empty()) return 0;

    uintptr_t kernel32 = FindRemoteModule(hProcess, "kernel32.dll");
    if (!kernel32) return 0;
    uintptr_t load_library =
        ResolveRemoteExport(hProcess, kernel32, "LoadLibraryA");
    if (!load_library) return 0;

    std::string path = module_name;
    path.push_back('\0');

    PVOID remote_path = nullptr;
    SIZE_T path_size = path.size();
    NTSTATUS st = Syscall::NtAllocateVirtualMemory(
        hProcess, &remote_path, 0, &path_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (st != 0 || !remote_path) return 0;

    SIZE_T written = 0;
    st = Syscall::NtWriteVirtualMemory(hProcess, remote_path, path.data(),
                                       path.size(), &written);
    if (st != 0 || written != path.size()) return 0;

    // mov rcx, path
    // mov rax, LoadLibraryA
    // call rax
    // ret
    uint8_t stub[32];
    size_t len = 0;
    auto put = [&](const void* p, size_t n) {
        std::memcpy(stub + len, p, n);
        len += n;
    };
    static const uint8_t kMovRcxImm64[] = {0x48, 0xB9};
    static const uint8_t kMovRaxImm64[] = {0x48, 0xB8};
    static const uint8_t kCallRax[] = {0x48, 0xFF, 0xD0};
    static const uint8_t kRet[] = {0xC3};
    uint64_t path64 = reinterpret_cast<uint64_t>(remote_path);
    uint64_t func64 = static_cast<uint64_t>(load_library);
    put(kMovRcxImm64, sizeof(kMovRcxImm64));
    put(&path64, sizeof(path64));
    put(kMovRaxImm64, sizeof(kMovRaxImm64));
    put(&func64, sizeof(func64));
    put(kCallRax, sizeof(kCallRax));
    put(kRet, sizeof(kRet));

    PVOID remote_stub = nullptr;
    SIZE_T stub_size = 0x1000;
    st = Syscall::NtAllocateVirtualMemory(
        hProcess, &remote_stub, 0, &stub_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (st != 0 || !remote_stub) return 0;

    st = Syscall::NtWriteVirtualMemory(hProcess, remote_stub, stub, len, &written);
    if (st != 0 || written != len) return 0;

    HANDLE hThread = nullptr;
    st = Syscall::NtCreateThreadEx(&hThread, THREAD_ALL_ACCESS, nullptr,
                                   hProcess, remote_stub, nullptr, 0, 0, 0,
                                   0, nullptr);
    if (st != 0 || !hThread) return 0;
    WaitForSingleObject(hThread, 10000);
    CloseHandle(hThread);

    return FindRemoteModule(hProcess, module_name);
}

uintptr_t ResolveRemoteModule(HANDLE hProcess, const char* module_name) {
    uintptr_t base = FindRemoteModule(hProcess, module_name);
    if (base) return base;
    return LoadRemoteModule(hProcess, module_name);
}

// Resolve a function in the TARGET's module by parsing its export table with
// ReadProcessMemory. We must not reuse our own process's resolved addresses:
// anti-tamper (Hyperion) re-randomizes system DLL bases per process.
uintptr_t ResolveRemoteExport(HANDLE hProcess, uintptr_t mod_base,
                              const char* func_name, uint16_t ordinal) {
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

    uint16_t target_ordinal = 0;
    if (ordinal != 0) {
        if (ordinal < exp.Base ||
            ordinal >= exp.Base + exp.NumberOfFunctions)
            return 0;
        target_ordinal = ordinal;
    } else {
        if (!exp.NumberOfNames || !exp.AddressOfNames) return 0;

        std::vector<DWORD> names(exp.NumberOfNames);
        if (!rva_read(names.data(), exp.AddressOfNames,
                      names.size() * sizeof(DWORD)))
            return 0;
        std::vector<WORD> ords(exp.NumberOfNames);
        if (!rva_read(ords.data(), exp.AddressOfNameOrdinals,
                      ords.size() * sizeof(WORD)))
            return 0;

        for (size_t i = 0; i < names.size(); ++i) {
            char name[256] = {0};
            if (!rva_read(name, names[i], sizeof(name) - 1)) continue;
            if (std::strcmp(name, func_name) != 0) continue;
            target_ordinal = ords[i];
            break;
        }
        if (target_ordinal == 0) return 0;
    }

    uint32_t idx = target_ordinal - exp.Base;
    if (idx >= exp.NumberOfFunctions) return 0;

    std::vector<DWORD> funcs(exp.NumberOfFunctions);
    if (!rva_read(funcs.data(), exp.AddressOfFunctions,
                  funcs.size() * sizeof(DWORD)))
        return 0;

    uint32_t func_rva = funcs[idx];
    if (func_rva == 0) return 0;

    // Exported RVAs inside the export directory are forwarders, e.g.
    // "NTDLL.RtlAllocateHeap". Resolve them recursively instead of returning
    // the address of the forwarder string.
    if (func_rva >= exp_dir.VirtualAddress &&
        func_rva < exp_dir.VirtualAddress + exp_dir.Size) {
        char forwarder[512] = {0};
        if (!rva_read(forwarder, func_rva, sizeof(forwarder) - 1))
            return 0;

        auto dot = std::string(forwarder).find('.');
        if (dot == std::string::npos) return 0;
        std::string fwd_str(forwarder);
        std::string forward_module = fwd_str.substr(0, dot);
        std::string forward_name = fwd_str.substr(dot + 1);

        uintptr_t forward_base = ResolveRemoteModule(hProcess, forward_module.c_str());
        if (!forward_base) return 0;

        if (forward_name.rfind('#', 0) == 0) {
            uint16_t fwd_ordinal =
                static_cast<uint16_t>(std::strtoul(forward_name.c_str() + 1,
                                                   nullptr, 10));
            return ResolveRemoteExport(hProcess, forward_base, nullptr,
                                       fwd_ordinal);
        }
        return ResolveRemoteExport(hProcess, forward_base, forward_name.c_str());
    }

    return mod_base + func_rva;
}

// Register the manually mapped image in the target's PEB/LDR so the loader
// sees it as a loaded module. Without this, GetModuleHandle/EnumProcessModules
// never find the DLL and the CRT's module-relative bookkeeping can misbehave.
//
// The PEB_LDR_DATA and LDR_DATA_TABLE_ENTRY layouts below are the stable x64
// Windows 10/11 offsets. Everything is validated before anything is written;
// if any read looks wrong we log a warning and skip registration rather than
// risk corrupting the target's module lists.
bool RegisterImageInTarget(HANDLE hProcess, uintptr_t remote_base,
                           size_t size_of_image, uintptr_t entry_point,
                           const std::wstring& dll_name) {
    // Read the PEB pointer via ProcessBasicInformation.
    PROCESS_BASIC_INFORMATION pbi{};
    SIZE_T pbi_len = sizeof(pbi);
    // ProcessBasicInformation = 0.
    if (!Syscall::NtQueryInformationProcess(
            hProcess, 0, &pbi, sizeof(pbi), &pbi_len) ||
        pbi_len < offsetof(PROCESS_BASIC_INFORMATION, PebBaseAddress)) {
        spdlog::warn("PEB/LDR: could not read ProcessBasicInformation");
        return false;
    }
    uintptr_t peb = reinterpret_cast<uintptr_t>(pbi.PebBaseAddress);
    if (!peb) {
        spdlog::warn("PEB/LDR: null PEB");
        return false;
    }

    auto read = [&](void* dst, uintptr_t addr, size_t n) {
        SIZE_T got = 0;
        return Syscall::NtReadVirtualMemory(
            hProcess, reinterpret_cast<PVOID>(addr), dst, n, &got) == 0 &&
               got == n;
    };
    auto write = [&](uintptr_t addr, const void* src, size_t n) {
        SIZE_T written = 0;
        return Syscall::NtWriteVirtualMemory(
            hProcess, reinterpret_cast<PVOID>(addr),
            const_cast<void*>(src), n, &written) == 0 && written == n;
    };

    // PEB->Ldr is at offset 0x18 on x64.
    uintptr_t ldr = 0;
    if (!read(&ldr, peb + 0x18, sizeof(ldr))) {
        spdlog::warn("PEB/LDR: could not read PEB->Ldr");
        return false;
    }
    if (!ldr) {
        spdlog::warn("PEB/LDR: null Ldr");
        return false;
    }

    // PEB_LDR_DATA list head offsets (x64):
    //   InLoadOrderModuleList      +0x10
    //   InMemoryOrderModuleList    +0x18
    //   InInitializationOrderModuleList +0x20
    struct HeadInfo {
        uintptr_t rva;
        const char* name;
    };
    const HeadInfo heads[3] = {
        {0x10, "InLoadOrderModuleList"},
        {0x18, "InMemoryOrderModuleList"},
        {0x20, "InInitializationOrderModuleList"},
    };

    LIST_ENTRY local_heads[3]{};
    for (int i = 0; i < 3; ++i) {
        if (!read(&local_heads[i], ldr + heads[i].rva, sizeof(LIST_ENTRY))) {
            spdlog::warn("PEB/LDR: could not read {}", heads[i].name);
            return false;
        }
        // A sane doubly-linked list head has non-null, distinct Flink/Blink
        // that do not point back at the head itself.
        if (!local_heads[i].Flink || !local_heads[i].Blink ||
            local_heads[i].Flink == local_heads[i].Blink ||
            local_heads[i].Flink == reinterpret_cast<LIST_ENTRY*>(ldr + heads[i].rva) ||
            local_heads[i].Blink == reinterpret_cast<LIST_ENTRY*>(ldr + heads[i].rva)) {
            spdlog::warn("PEB/LDR: {} head looks invalid; skipping registration",
                         heads[i].name);
            return false;
        }
    }

    // Build an LDR_DATA_TABLE_ENTRY in a remote scratch buffer.
    // x64 layout (Windows 10/11):
    //   0x00 InLoadOrderLinks       (LIST_ENTRY, 16)
    //   0x10 InMemoryOrderLinks     (LIST_ENTRY, 16)
    //   0x20 InInitializationOrderLinks (LIST_ENTRY, 16)
    //   0x30 DllBase               (8)
    //   0x38 EntryPoint            (8)
    //   0x40 SizeOfImage           (4)
    //   0x44 Reserved1            (4)
    //   0x48 FullDllName          (UNICODE_STRING, 16)
    //   0x58 BaseDllName          (UNICODE_STRING, 16)
    constexpr size_t kEntrySize = 0x100;
    PVOID entry_buf = nullptr;
    SIZE_T entry_size = kEntrySize;
    NTSTATUS st = Syscall::NtAllocateVirtualMemory(
        hProcess, &entry_buf, 0, &entry_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (st != 0 || !entry_buf) {
        spdlog::warn("PEB/LDR: scratch allocation failed");
        return false;
    }
    uintptr_t entry = reinterpret_cast<uintptr_t>(entry_buf);

    std::vector<uint8_t> zeroed(kEntrySize, 0);
    if (!write(entry, zeroed.data(), zeroed.size())) {
        spdlog::warn("PEB/LDR: could not zero scratch entry");
        return false;
    }

    // UNICODE_STRING for the base DLL name (length in bytes, max 16-bit).
    wchar_t name_buf[32];
    size_t name_len = dll_name.size();
    if (name_len > 30) name_len = 30;
    std::memcpy(name_buf, dll_name.data(), name_len * sizeof(wchar_t));
    uint16_t name_wlen = static_cast<uint16_t>(name_len * sizeof(wchar_t));
    UNICODE_STRING base_name{};
    base_name.Length = name_wlen;
    base_name.MaximumLength = static_cast<uint16_t>(sizeof(name_buf));
    base_name.Buffer = reinterpret_cast<PWSTR>(entry + 0x58 + 8);

    // Write the static fields of the entry.
    struct Field {
        uintptr_t off;
        const void* val;
        size_t n;
    };
    uint16_t sz_image = static_cast<uint16_t>(size_of_image);
    Field fields[] = {
        {0x30, &remote_base, sizeof(remote_base)},
        {0x38, &entry_point, sizeof(entry_point)},
        {0x40, &sz_image, sizeof(sz_image)},
        {0x48, &base_name, sizeof(base_name)},
        {0x58, &base_name, sizeof(base_name)},
    };
    for (const auto& f : fields) {
        if (!write(entry + f.off, f.val, f.n)) {
            spdlog::warn("PEB/LDR: field write failed at 0x{:x}", f.off);
            return false;
        }
    }
    // BaseDllName.Buffer points into the entry itself; write the name bytes.
    if (!write(reinterpret_cast<uintptr_t>(base_name.Buffer), name_buf,
               name_len * sizeof(wchar_t))) {
        spdlog::warn("PEB/LDR: could not write module name");
        return false;
    }

    // Link the new entry into each of the three lists (append at the tail).
    // LIST_ENTRY offsets within the entry:
    constexpr uintptr_t kLoadOrder = 0x00;
    constexpr uintptr_t kMemOrder = 0x10;
    constexpr uintptr_t kInitOrder = 0x20;
    const uintptr_t entry_offsets[3] = {kLoadOrder, kMemOrder, kInitOrder};

    for (int i = 0; i < 3; ++i) {
        LIST_ENTRY head = local_heads[i];
        // head.Blink is the remote address of the tail entry's LIST_ENTRY.

        uintptr_t e_off = entry_offsets[i];
        auto new_entry_links =
            reinterpret_cast<LIST_ENTRY*>(entry + e_off);

        LIST_ENTRY new_links{};
        new_links.Flink = reinterpret_cast<LIST_ENTRY*>(ldr + heads[i].rva);
        new_links.Blink = head.Blink;  // remote address of the tail entry

        if (!write(entry + e_off, &new_links, sizeof(LIST_ENTRY))) {
            spdlog::warn("PEB/LDR: could not write {} links", heads[i].name);
            return false;
        }
        // tail.Flink -> new entry (tail's LIST_ENTRY is at the remote
        // address head.Blink; Flink is its first field, offset 0).
        if (!write(reinterpret_cast<uintptr_t>(head.Blink),
                  &new_entry_links, sizeof(new_entry_links))) {
            spdlog::warn("PEB/LDR: could not update {} tail", heads[i].name);
            return false;
        }
        // head.Blink -> new entry's LIST_ENTRY
        if (!write(ldr + heads[i].rva + offsetof(LIST_ENTRY, Blink),
                  &new_entry_links, sizeof(new_entry_links))) {
            spdlog::warn("PEB/LDR: could not update {} head", heads[i].name);
            return false;
        }
    }

    spdlog::info("Registered image in target PEB/LDR ({:x} bytes)",
                 size_of_image);
    return true;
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
    //
    // The image itself is allocated RW only. A single small scratch page is
    // allocated RWX separately to hold the TLS/entry stubs. This keeps the
    // RWX footprint to one page instead of the whole mapped image — a large
    // RWX region is a strong Windows Defender / EDR heuristic and is the
    // main reason injection gets flagged and the target is killed.
    PVOID remote_base = nullptr;
    SIZE_T region_size = info.size_of_image;
    NTSTATUS status = Syscall::NtAllocateVirtualMemory(
        hProcess, &remote_base, 0, &region_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (status != 0 || !remote_base) {
        spdlog::error("NtAllocateVirtualMemory failed: 0x{:x}", status);
        return false;
    }
    spdlog::info("Allocated image at 0x{:p}", remote_base);

    // Scratch page for the TLS-callback and entry stubs (needs execute).
    PVOID stub_region = nullptr;
    SIZE_T stub_size = 0x1000;
    status = Syscall::NtAllocateVirtualMemory(
        hProcess, &stub_region, 0, &stub_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (status != 0 || !stub_region) {
        spdlog::error("Stub scratch allocation failed: 0x{:x}", status);
        return false;
    }
    spdlog::info("Allocated stub scratch at 0x{:p}", stub_region);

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

        for (auto p = rel_base; p + sizeof(IMAGE_BASE_RELOCATION) <= rel_end; ) {
            auto* block = reinterpret_cast<IMAGE_BASE_RELOCATION*>(p);
            if (!block->SizeOfBlock || block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION))
                break;
            auto count = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
            auto* entries = reinterpret_cast<WORD*>(block + 1);
            auto block_dst = reinterpret_cast<uint8_t*>(remote_base) + block->VirtualAddress;

            for (WORD i = 0; i < count; ++i) {
                WORD type = entries[i] >> 12;
                WORD offset = entries[i] & 0xFFF;
                auto where = block_dst + offset;

                // Guard against entries that wander outside the relocation
                // block or past the end of the mapped image.
                if (where < block_dst ||
                    where + 8 > reinterpret_cast<uint8_t*>(remote_base) +
                                   info.size_of_image)
                    continue;

                if (type == IMAGE_REL_BASED_DIR64) {
                    uint64_t val = 0;
                    SIZE_T got = 0;
                    if (Syscall::NtReadVirtualMemory(hProcess, where, &val, sizeof(val), &got) != 0 ||
                        got != sizeof(val)) {
                        spdlog::error("Relocation read failed at 0x{:x}", offset);
                        return false;
                    }
                    val += static_cast<uint64_t>(delta);
                    SIZE_T written = 0;
                    if (Syscall::NtWriteVirtualMemory(hProcess, where, &val, sizeof(val), &written) != 0 ||
                        written != sizeof(val)) {
                        spdlog::error("Relocation write failed at 0x{:x}", offset);
                        return false;
                    }
                } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                    uint32_t val = 0;
                    SIZE_T got = 0;
                    if (Syscall::NtReadVirtualMemory(hProcess, where, &val, sizeof(val), &got) != 0 ||
                        got != sizeof(val)) {
                        spdlog::error("Relocation read failed at 0x{:x}", offset);
                        return false;
                    }
                    val += static_cast<uint32_t>(delta);
                    SIZE_T written = 0;
                    if (Syscall::NtWriteVirtualMemory(hProcess, where, &val, sizeof(val), &written) != 0 ||
                        written != sizeof(val)) {
                        spdlog::error("Relocation write failed at 0x{:x}", offset);
                        return false;
                    }
                }
                // Other relocation types (ABSOLUTE, HIGH, LOW, etc.) need no
                // adjustment and are ignored.
            }
            p += block->SizeOfBlock;
        }
        spdlog::info("Applied relocations (delta: 0x{:x})", delta);
    } else {
        spdlog::info("Relocations skipped (delta=0 or no reloc dir)");
    }

    // Phase 5: Resolve imports inside the TARGET process.
    //
    // Import addresses are process-local. Resolving them with the injector's
    // LoadLibrary/GetProcAddress leaves addresses from the wrong process image
    // in the remote IAT, which crashes on the first call (and is especially
    // visible when anti-tamper relocates system DLLs differently per process).
    {
        auto& imp_dir = info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imp_dir.Size) {
            const uint32_t imp_end = imp_dir.VirtualAddress + imp_dir.Size;
            uint32_t rva = imp_dir.VirtualAddress;
            int resolved = 0;
            while (rva + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= imp_end) {
                auto raw = RvaToRaw(info, rva);
                if (!raw) break;
                auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(bytes.data() + raw);
                if (!desc->Name) break;

                auto name_raw = RvaToRaw(info, desc->Name);
                if (!name_raw) break;
                const char* dll_name = reinterpret_cast<const char*>(bytes.data() + name_raw);

                uintptr_t module_base = ResolveRemoteModule(hProcess, dll_name);
                if (!module_base) {
                    spdlog::error("Cannot load {} in target", dll_name);
                    return false;
                }

                // The lookup table is authoritative for names/ordinals; fall
                // back to FirstThunk only for unusual images without one.
                uint32_t lookup_rva = desc->OriginalFirstThunk ?
                                      desc->OriginalFirstThunk :
                                      desc->FirstThunk;
                uint32_t iat_rva = desc->FirstThunk;

                uint32_t trva = lookup_rva;
                uint32_t iat_entry = 0;
                while (true) {
                    auto thunk_raw = RvaToRaw(info, trva);
                    if (!thunk_raw) break;
                    auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(bytes.data() + thunk_raw);
                    if (!thunk->u1.Function) break;

                    uint16_t ordinal = 0;
                    const char* func_name = nullptr;

                    if ((thunk->u1.AddressOfData & IMAGE_ORDINAL_FLAG64) != 0) {
                        ordinal = static_cast<uint16_t>(
                            thunk->u1.AddressOfData & 0x7FFF);
                    } else {
                        auto func_raw = RvaToRaw(info,
                                                 static_cast<uint32_t>(
                                                     thunk->u1.AddressOfData));
                        if (!func_raw) break;
                        auto* hint = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                            bytes.data() + func_raw);
                        func_name = reinterpret_cast<const char*>(hint->Name);
                    }

                    uintptr_t func_addr = ResolveRemoteExport(
                        hProcess, module_base, func_name, ordinal);
                    if (!func_addr) {
                        spdlog::error("Unresolved in target: {}!{}",
                                      dll_name,
                                      func_name ? func_name : "<ordinal>");
                        return false;
                    }

                    auto remote_thunk = reinterpret_cast<uint8_t*>(remote_base) +
                                        iat_rva + iat_entry;
                    SIZE_T written = 0;
                    NTSTATUS st = Syscall::NtWriteVirtualMemory(
                        hProcess, remote_thunk, &func_addr, sizeof(func_addr),
                        &written);
                    if (st != 0 || written != sizeof(func_addr)) {
                        spdlog::error("IAT write failed for {}!{}",
                                      dll_name,
                                      func_name ? func_name : "<ordinal>");
                        return false;
                    }
                    ++resolved;

                    trva += sizeof(IMAGE_THUNK_DATA64);
                    iat_entry += sizeof(IMAGE_THUNK_DATA64);
                }
                rva += sizeof(IMAGE_IMPORT_DESCRIPTOR);
            }
            spdlog::info("Imports resolved in target ({} functions)", resolved);
        }
    }

    // Phase 5b: Resolve delay-load imports, if this image uses them.
    // Delay imports are not needed for DllMain, but resolving them up front
    // prevents a first-use crash inside the core.
    {
        auto& delay_dir =
            info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
        if (delay_dir.Size) {
            const uint32_t delay_end = delay_dir.VirtualAddress + delay_dir.Size;
            uint32_t rva = delay_dir.VirtualAddress;
            int resolved = 0;
            while (rva + sizeof(IMAGE_DELAYLOAD_DESCRIPTOR) <= delay_end) {
                auto raw = RvaToRaw(info, rva);
                if (!raw) break;
                auto* desc = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR*>(
                    bytes.data() + raw);
                if (!desc->DllNameRVA) break;

                auto name_raw = RvaToRaw(info, desc->DllNameRVA);
                if (!name_raw) break;
                const char* dll_name =
                    reinterpret_cast<const char*>(bytes.data() + name_raw);

                uintptr_t module_base = ResolveRemoteModule(hProcess, dll_name);
                if (!module_base) {
                    spdlog::error("Cannot delay-load {} in target", dll_name);
                    return false;
                }

                // Delay imports have a separate name table (ILT) and address
                // table (IAT). Read the hint/name or ordinal from the ILT and
                // write the resolved target address into the IAT.
                uint32_t lookup_rva = desc->ImportNameTableRVA;
                uint32_t iat_rva = desc->ImportAddressTableRVA;

                uint32_t lookup_entry = 0;
                uint32_t iat_entry = 0;
                while (true) {
                    auto lookup_raw = RvaToRaw(info, lookup_rva + lookup_entry);
                    if (!lookup_raw) break;
                    auto* entry = reinterpret_cast<IMAGE_THUNK_DATA64*>(
                        bytes.data() + lookup_raw);
                    if (!entry->u1.Function) break;

                    uint16_t ordinal = 0;
                    const char* func_name = nullptr;

                    if ((entry->u1.AddressOfData & IMAGE_ORDINAL_FLAG64) != 0) {
                        ordinal = static_cast<uint16_t>(
                            entry->u1.AddressOfData & 0x7FFF);
                    } else {
                        auto func_raw = RvaToRaw(info,
                                                 static_cast<uint32_t>(
                                                     entry->u1.AddressOfData));
                        if (!func_raw) break;
                        auto* hint = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                            bytes.data() + func_raw);
                        func_name = reinterpret_cast<const char*>(hint->Name);
                    }

                    uintptr_t func_addr = ResolveRemoteExport(
                        hProcess, module_base, func_name, ordinal);
                    if (!func_addr) {
                        spdlog::error("Unresolved delay import in target: {}!{}",
                                      dll_name,
                                      func_name ? func_name : "<ordinal>");
                        return false;
                    }

                    auto remote_thunk = reinterpret_cast<uint8_t*>(remote_base) +
                                        iat_rva + iat_entry;
                    SIZE_T written = 0;
                    NTSTATUS st = Syscall::NtWriteVirtualMemory(
                        hProcess, remote_thunk, &func_addr, sizeof(func_addr),
                        &written);
                    if (st != 0 || written != sizeof(func_addr)) {
                        spdlog::error("Delay IAT write failed for {}!{}",
                                      dll_name,
                                      func_name ? func_name : "<ordinal>");
                        return false;
                    }
                    ++resolved;

                    lookup_entry += sizeof(IMAGE_THUNK_DATA64);
                    iat_entry += sizeof(IMAGE_THUNK_DATA64);
                }
                rva += sizeof(IMAGE_DELAYLOAD_DESCRIPTOR);
            }
            if (resolved)
                spdlog::info("Delay imports resolved in target ({} functions)",
                             resolved);
        }
    }

    // Phase 6: Reprotect sections to their proper protections BEFORE running
    // TLS callbacks and the entry point. The image was allocated RW; code
    // sections must be executable for the TLS callbacks (which call into CRT
    // code inside the image) and for the entry point. This also removes the
    // large RWX footprint that triggers Defender/EDR heuristics.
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

    // Phase 5c: Invoke TLS callbacks (DLL_PROCESS_ATTACH) for the manually
    // mapped image. The Windows loader normally does this before DllMain; a
    // reflective mapper must do it explicitly or TLS-using CRT code can fail.
    {
        auto& tls_dir =
            info.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (tls_dir.Size) {
            auto tls_raw = RvaToRaw(info, tls_dir.VirtualAddress);
            if (tls_raw) {
                auto* tls = reinterpret_cast<IMAGE_TLS_DIRECTORY64*>(
                    bytes.data() + tls_raw);
                // The TLS directory fields are VAs in the on-disk image, so
                // subtract the preferred base to turn them into RVAs.
                uintptr_t callbacks_rva =
                    tls->AddressOfCallBacks >= info.preferred_base
                        ? tls->AddressOfCallBacks - info.preferred_base
                        : tls->AddressOfCallBacks;

                if (callbacks_rva) {
                    auto cb_raw = RvaToRaw(info, callbacks_rva);
                    if (cb_raw) {
                        auto* callbacks = reinterpret_cast<uintptr_t*>(
                            bytes.data() + cb_raw);

                        // Collect the zero-terminated callback VA list and
                        // convert each VA to an RVA for the remote image.
                        std::vector<uintptr_t> cb_rvas;
                        for (size_t i = 0; i < 256; ++i) {
                            if (cb_raw + (i + 1) * sizeof(uintptr_t) >
                                bytes.size())
                                break;
                            uintptr_t va = callbacks[i];
                            if (va == 0) break;
                            uintptr_t rva = va >= info.preferred_base
                                                ? va - info.preferred_base
                                                : va;
                            cb_rvas.push_back(rva);
                        }

                        if (!cb_rvas.empty()) {
                            // Use the shared RWX scratch page (stub_region) for the
                            // per-callback stubs instead of allocating another RWX
                            // region. One small RWX page is far less likely to trip
                            // Defender/EDR than a fresh RWX allocation per stage.
                            // Each stub is spaced 0x100 bytes; the first half of the
                            // 0x1000 scratch page (0x800) holds up to 8 callbacks,
                            // leaving the second half for the entry stub (Phase 7).
                            const size_t kMaxCallbacks = 0x800 / 0x100;
                            if (cb_rvas.size() > kMaxCallbacks) {
                                spdlog::warn("TLS callback count ({}) exceeds scratch "
                                             "capacity; skipping TLS callbacks",
                                             cb_rvas.size());
                            } else {
                                static const uint8_t kMovRcxImm64[] = {0x48, 0xB9};
                                static const uint8_t kMovRdx1[] = {
                                    0x48, 0xC7, 0xC2, 0x01, 0x00, 0x00, 0x00
                                };
                                static const uint8_t kXorR8[] = {0x4D, 0x31, 0xC0};
                                static const uint8_t kMovRaxImm64[] = {0x48, 0xB8};
                                static const uint8_t kCallRax[] = {0x48, 0xFF, 0xD0};
                                static const uint8_t kRet[] = {0xC3};

                                uint64_t hmod64 =
                                    reinterpret_cast<uint64_t>(remote_base);

                                NTSTATUS st = 0;
                                for (size_t i = 0; i < cb_rvas.size(); ++i) {
                                    uint64_t cb64 =
                                        reinterpret_cast<uint64_t>(remote_base) +
                                        cb_rvas[i];

                                    uint8_t stub[64];
                                    size_t len = 0;
                                    auto put = [&](const void* p, size_t n) {
                                        std::memcpy(stub + len, p, n);
                                        len += n;
                                    };
                                    put(kMovRcxImm64, sizeof(kMovRcxImm64));
                                    put(&hmod64, sizeof(hmod64));
                                    put(kMovRdx1, sizeof(kMovRdx1));
                                    put(kXorR8, sizeof(kXorR8));
                                    put(kMovRaxImm64, sizeof(kMovRaxImm64));
                                    put(&cb64, sizeof(cb64));
                                    put(kCallRax, sizeof(kCallRax));
                                    put(kRet, sizeof(kRet));

                                    auto stub_addr =
                                        reinterpret_cast<uint8_t*>(stub_region) +
                                        i * 0x100;
                                    SIZE_T written = 0;
                                    st = Syscall::NtWriteVirtualMemory(
                                        hProcess, stub_addr, stub, len,
                                        &written);
                                    if (st != 0 || written != len) {
                                        spdlog::error("TLS stub write failed");
                                        break;
                                    }

                                    HANDLE hThread = nullptr;
                                    st = Syscall::NtCreateThreadEx(
                                        &hThread, THREAD_ALL_ACCESS, nullptr,
                                        hProcess, stub_addr, nullptr, 0, 0,
                                        0, 0, nullptr);
                                    if (st == 0 && hThread) {
                                        WaitForSingleObject(hThread, 10000);
                                        CloseHandle(hThread);
                                    }
                                }
                                spdlog::info("TLS callbacks invoked");
                            }
                        }
                    }
                }
            }
        }
    }

    // Phase 5d: Register the mapped image in the target PEB/LDR so the
    // loader and module enumeration can find it. Best-effort: failure here
    // is logged but does not abort injection.
    {
        auto fname = dll_path.filename().wstring();
        if (fname.empty()) fname = L"ExoGen.dll";
        RegisterImageInTarget(hProcess, reinterpret_cast<uintptr_t>(remote_base),
                              info.size_of_image,
                              reinterpret_cast<uintptr_t>(remote_base) +
                                  info.nt->OptionalHeader.AddressOfEntryPoint,
                              fname);
    }

    // Phase 7: run the entry point on a NEW thread.
    //
    // Hijacking an existing thread by repointing RIP at the entry is fatal:
    // _DllMainCRTStartup eventually returns and pops a bogus return address
    // off the hijacked thread's stack, crashing the host process instantly.
    // Instead, a small stub is written into the shared RWX scratch page; a
    // fresh thread (NtCreateThreadEx) starts there, calls the entry with the
    // correct arguments, and terminates itself.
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

    // Entry stub goes in the second half of the shared RWX scratch page
    // (stub_region + 0x800), well away from the TLS callback stubs.
    auto stub_addr = reinterpret_cast<uint8_t*>(stub_region) + 0x800;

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
