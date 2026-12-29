# RobRush offsets system

Roblox ships a new client build every 1–4 days and internal structure layouts
shift between builds. RobRush therefore has **zero hardcoded offsets**. This
document explains how the offsets system works, what it guarantees, and —
when a pattern breaks on a new build — the exact recipe to recalibrate it.

Everything that cannot be measured is reported as **UNKNOWN**. Nothing is
guessed, invented, or copied from stale offset dumps.

---

## How it works

```
RobRush::Init
  └─ Offsets::Scan()                    (src/core/offsets.cpp)
       ├─ read module bounds of RobloxPlayerBeta.exe (ASLR-safe)
       ├─ read the build version from the module's version resource
       ├─ OffsetScanner::*              (src/core/offset_scanner.cpp)
       │    ScriptContext, TaskScheduler, luau_load, lua_newthread,
       │    DataModel field offset, ScriptsRunning list offset
       ├─ Luau::Resolve()               (src/unc/lua_api.cpp)
       │    the ~30 functions of the Luau C API, each via its own
       │    candidate-pattern vector
       ├─ validate every address lands INSIDE the module image
       ├─ FillFromCache()               (manual overrides, below)
       ├─ SaveCache()                   (%APPDATA%\RobRush\offsets\<version>.ini)
       └─ publish the report over IPC → the EXE "Offsets" tab
```

Guarantees:

- Every discovered function address is validated against the module image
  bounds; an address outside the module is rejected, never used.
- The cache stores **RVAs** (not absolute addresses), keyed by build version —
  ASLR-safe, and never reused across a different build version.
- Every entry is either `FOUND` (with an RVA/field value) or `UNKNOWN`
  (explicitly not calibrated). The report is visible in the EXE Offsets tab
  and mirrored to the console.
- Execution is gated: `Offsets::IsExecutionReady()` requires ScriptContext +
  `luau_load` + the Luau core API. Without them, script execution functions
  log a warning instead of crashing.

---

## What lives where

| File | Contains |
| :--- | :--- |
| `src/core/offset_scanner.cpp` | Pattern vectors for Roblox internals: ScriptContext, TaskScheduler, `luau_load`, `lua_newthread`, DataModel field offset, ScriptsRunning list offset |
| `src/unc/lua_api.cpp` | One candidate-pattern vector per Luau C API function (`lua_pushstring`, `lua_pcall`, `lua_loadbuffer`, …) |
| `src/core/offsets.cpp` | Central registry: validation, build-version detection, per-build cache, manual overrides, IPC report |
| `src/core/offset_profiles.cpp` | **Dump profiles**: parses rbxoffsets-format dumps, matches them to the running build, feeds DataModel via `FakeDataModel::Pointer` |
| `assets/offsets/version-*.txt` | Bundled profiles (shipped with every release): `version-dad5a61e875c45b3` (full dump, 1697 offsets) and older builds |
| `docs/OFFSETS.md` | This document |

Pattern syntax: space-separated hex bytes, `?` = wildcard nibble/byte, e.g.
`"48 8B 0D ? ? ? ? 48 8B 01"`.

---

## Dump profiles — automatic offsets for a specific build

RobRush also supports **version-matched offset dumps** (rbxoffsets format):

```
# Roblox Version  : version-dad5a61e875c45b3
Instance::Parent = 0x60
FakeDataModel::Pointer = 0x940f410
DataModel::PlaceId = 0x1a8
... (1697 entries)
```

The version can come from the `# Roblox Version  : ...` header **or** from the
file name itself — any file named `version-<hash>.txt` works even without a
header, which is the convention RobRush bundles.

How the system uses them **by itself**:

1. Every release bundles known profiles in `assets/offsets/`:
   - `version-dad5a61e875c45b3` — full dump, **1697** offsets
     (`FakeDataModel::Pointer = 0x940f410`)
   - `version-52ce6b53b208434f` — bundled subset
     (`FakeDataModel::Pointer = 0x940d350`)
2. You can drop ANY new rbxoffsets dump into
   `%APPDATA%\RobRush\offsets_profiles\` — no rebuild, no rename needed.
   When the same version exists in both places, the **user copy wins**.
3. At injection the core reads the running client's install folder
   (`...\Roblox\Versions\version-<hash>\RobloxPlayerBeta.exe` — the folder
   name is the version id) and loads the matching profile. The build id
   shown everywhere (console, Offsets tab, cache file name) IS that hash —
   e.g. `version-dad5a61e875c45b3`.
4. The profile appears in the Offsets tab (`Profile` + `FakeDataModel::Pointer`
   entries) and, most importantly, provides a **pattern-free path to the
   DataModel**: `FakeDataModel::Pointer` (an RVA into the module) → read →
   `+FakeDataModel::RealDataModel` → the live DataModel. When a Roblox push
   breaks the ScriptContext/DataModel patterns, this keeps the reflection
   features working on that exact build.
5. The EXE **Offsets tab** lists every profile found on disk (bundled + user,
   with entry counts and source), marks the one matching the running build
   with `ACTIVE`, and has a **Rescan** button that picks up newly dropped
   dumps without restarting anything.

Priority: pattern-scan results are still preferred; a profile fills the gaps
for the values the patterns could not find.

---

## Recipe: recalibrating on a new Roblox build

### Step 1 — see what broke

1. Inject and open the **Console** tab (or the in-game overlay console).
2. Look for lines like:
   - `Offsets: resolved 24/33 entries for build 0.6xx.y`
   - `Luau API: lua_pcall not resolved`
   - `ScriptContext not found (unsupported build?)`
3. Open the **Offsets** tab in the EXE — every `UNKNOWN` line names the entry
   that needs a new pattern.

### Step 2 — find a fresh pattern

Use any static/dynamic analysis tool (x64dbg, IDA, Ghidra) on the
`RobloxPlayerBeta.exe` of the current build. Recommended anchors:

- **`luau_load`** — scan for the Lua chunkname strings the client passes
  (e.g. `"...=rbxasset..."`), or find `lua_load`'s distinctive
  `luaS_newlstr` call sequence; the Luau `lua_load` prologue is small and
  stable.
- **Luau C API (`lua_pcall`, `lua_pushstring`, …)** — these are tiny wrappers;
  once `lua_load`/`lua_newthread` are located, the surrounding functions are
  found by xref-distance walking. The pattern vectors in `lua_api.cpp`
  document the historical shapes.
- **ScriptContext** — reachable from the TaskScheduler: the scheduler's job
  list holds `TaskScheduler::Job` objects; the script job's vtable leads to
  `ScriptContext`. The scanner tries this path first; a failed result usually
  means the job-list offset shifted — update `ScriptsRunningListOffset` /
  `ScanForTaskScheduler` patterns.
- **DataModel offset** — a field offset inside ScriptContext, found by
  scanning the ScriptContext construction routine for the pointer store into
  the DataModel global.

Pattern rules of thumb:

- Anchor on unique instruction sequences, not on data pointers (pointers move
  every build; instruction shapes survive longer).
- Prefer patterns including a RIP-relative load (`48 8B 0D ? ? ? ?`) — the
  scanner resolves the displacement for you.
- Keep the old pattern in the vector; candidates are tried in order and the
  first hit wins.

### Step 3 — add the pattern and rebuild

```cpp
// src/core/offset_scanner.cpp (or src/unc/lua_api.cpp)
static const std::vector<std::string> patterns = {
    "48 8B 0D ? ? ? ? 48 8B 01 FF 90 ? ? ? ? 48 8B D8",   // old builds
    "YOUR_NEW_SIGNATURE_HERE",                            // current build
};
```

Rebuild, redeploy, re-inject, and check the Offsets tab again.

### Step 4 (no rebuild) — manual override

If you already know the correct value and don't want to rebuild, drop an
override into the per-build cache file:

```
%APPDATA%\RobRush\offsets\<version>.ini
```

`<version>` is the build id shown in the Offsets tab and the console
(`Offsets: Roblox build ...`) — the install-folder version hash
(`version-<hash>`) when available, otherwise the client ProductVersion. File
format (same INI the scanner writes — just edit it):

```ini
# name=value is_rva          (1 = RVA relative to module base, 0 = field offset)
lua_pcall=0x2c9f40 1
ScriptContext=0x77c9e8 1
DataModel offset=0x148 0
```

- Values may be decimal or `0x` hex.
- Only entries reported as `UNKNOWN` are filled from this file; fresh scan
  results always win.
- RVAs are validated against the module image size before use.
- Delete the file (or press nothing — every new build gets a fresh file) to
  discard overrides.

---

## Why not just ship offsets?

Static offset lists rot within days, are build-specific, and are the single
most common source of "executor crashes on update" reports. RobRush's design
goal is different:

1. **Scan at runtime** — works on any build the patterns cover.
2. **Validate everything** — an out-of-module address can never be used.
3. **Report honestly** — `UNKNOWN` means unknown; the function stubs warn
   instead of dereferencing garbage.
4. **Recover fast** — pattern vectors and per-build override files mean a new
   build is a two-minute fix, not a code archaeology session.
