#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Offsets {

// One discovered offset/function. `value` is an RVA relative to the module base
// when `is_rva` is true, or a raw field offset (relative to a struct base)
// when false. A value of 0 with `found == false` means "not calibrated".
struct Entry {
    std::string name;
    std::string category;   // "Roblox" | "Luau" | "cached"
    uintptr_t   value = 0;
    bool        is_rva = true;
    bool        found = false;
};

// Scan the running Roblox build for every known internal address and Luau-API
// function. Returns true when the minimum set needed to execute scripts
// (ScriptContext + luau_load + core Luau API) resolved.
bool Scan();

// Clear all caches and force a fresh re-scan on the next Scan().
void Invalidate();

// Roblox client version (ProductVersion), or "unknown" if it cannot be read.
std::string BuildVersion();

// All discovered entries, for the diagnostics UI. Returned by value under
// the lock so a concurrent Invalidate()/Scan() cannot dangle the result.
std::vector<Entry> Report();

// Absolute address for a named entry (base + RVA), or 0 if not found.
uintptr_t Get(const std::string& name);

// True when ScriptContext, luau_load and the Luau API core all resolved.
bool IsExecutionReady();

}  // namespace Offsets
