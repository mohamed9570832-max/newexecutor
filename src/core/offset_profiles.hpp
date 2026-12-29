#pragma once

// Offset profiles — version-matched offset dumps (rbxoffsets format).
//
// RobRush derives offsets by pattern scanning at runtime; when a Roblox push
// breaks a pattern, a dumped profile for the exact client build fills the gap
// automatically.
//
// A profile is a plain text file in the rbxoffsets dump format:
//
//   # Roblox Version  : version-52ce6b53b208434f
//   Instance::Parent = 0x60
//   FakeDataModel::Pointer = 0x940d350
//   ...
//
// Profiles are loaded from (later wins):
//   1. <exe dir>\assets\offsets\*.txt          (bundled with the release)
//   2. %APPDATA%\RobRush\offsets_profiles\*.txt (drop any new dump here)
//
// The running build is matched by its install folder name (the Roblox client
// lives in ...\Roblox\Versions\version-<hash>\RobloxPlayerBeta.exe — the
// folder IS the version id). FakeDataModel::Pointer is special: it is an RVA
// into RobloxPlayerBeta.exe pointing at the global fake-DataModel pointer
// executors use to reach the real DataModel without pattern scanning.

#include <cstdint>
#include <string>
#include <vector>

namespace OffsetProfiles {

struct Entry {
    std::string cls;
    std::string prop;
    uintptr_t value = 0;
};

// Load every profile file from the search dirs. Idempotent; call again to
// rescan. Returns the number of profiles found in total.
size_t LoadProfiles();

// True when a profile matching the RUNNING build is loaded.
bool HasActiveProfile();

// The active profile's version id (e.g. "version-52ce6b53b208434f").
// Returned by value: the profile table can be rebuilt under the lock, so a
// reference into it would dangle as soon as the mutex is released.
std::string ActiveVersion();

// Number of entries in the active profile.
size_t ActiveCount();

// Class::Property lookup in the active profile ("FakeDataModel", "Pointer").
uintptr_t Get(const std::string& cls, const std::string& prop);

// All entries of the active profile (for diagnostics). Returned by value for
// the same lifetime-safety reason as ActiveVersion().
std::vector<Entry> ActiveEntries();

// One loaded profile file, for listing in the UI.
struct Info {
    std::string version;   // "version-dad5a61e875c45b3"
    std::string source;    // full path of the file it came from
    bool bundled = false;  // true = shipped next to the binary, false = user dir
    size_t entries = 0;
    bool active = false;   // matches the running build
};

// Snapshot of every loaded profile file (bundled + user dirs, deduped by
// version — when the same version appears in several search dirs, the LATER
// dir wins, matching the load precedence).
std::vector<Info> ListProfiles();

// Read the running client's version-hash from its install folder
// ("version-<hash>"), or "" when it cannot be determined.
std::string RunningVersionHash();

// Forget everything (rescan next time).
void Invalidate();

}  // namespace OffsetProfiles
