# RobRush — Roblox Luau Executor

![Version](https://img.shields.io/badge/version-1.2.0-blue)
![Platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey)
![Build](https://img.shields.io/github/actions/workflow/status/YOU/RobRush/build.yml)

> Full internal Roblox executor framework. A modern glassy desktop GUI
> (`RobRush.exe`, SaaS-style layout + acrylic backdrop) drives a manual-mapped
> core (`RobRush.dll`) inside the Roblox process over a named-pipe IPC
> channel: script editor, scripts browser, live console, offsets diagnostics
> and settings — all in the EXE. In-game there is an ImGui overlay with the
> same editor, toggled by a configurable hotkey.

> ⚠️ **Windows flags the download as dangerous?** That is an expected
> *heuristic* warning for an unsigned executor — not a confirmed trojan.
> Verify your download against the published `SHA256SUMS.txt` and read
> **[docs/TRUST.md](docs/TRUST.md)** for restore/whitelist steps and the
> code-signing roadmap.

---

## What's in the box

- **RobRush.exe** — the desktop GUI host (this is the main window you use):
  - **Injector tab** — live Roblox process detection, one-click manual-map
    injection (x64 MASM syscall stub — no `LoadLibrary`, no
    `CreateRemoteThread`), auto-inject when Roblox starts, admin/dll status
    cards.
  - **Editor tab** — Luau source editor with Ctrl+Enter execution over IPC.
  - **Scripts tab** — workspace scripts browser (load / execute / delete /
    create / open folder).
  - **Console tab** — unified colorized log of host + injected core output.
  - **Offsets tab** — live calibration report from the running Roblox build:
    every entry shown as `FOUND (RVA)` or `UNKNOWN` — nothing is faked. Also
    lists every offset profile on disk (bundled + user dumps), marks the one
    matching the running build, and rescans new dumps without a restart.
  - **Settings tab** — writes the same `config.ini` the core reads.
- **RobRush.dll** — the in-process core: D3D11 `Present` hook + ImGui overlay
  (editor / scripts / console / offsets / settings / about), `luau_load`
  capture, UNC API surface, and the IPC client that mirrors its console back
  to the EXE and executes scripts sent from the EXE.
- **IPC** — `\\.\pipe\RobRushIPC`, length-prefixed text frames
  (`src/ipc/protocol.hpp`): `LOG`, `STATUS`, `OFFSETS`, `EXEC`, `REQOFFSETS`,
  `HELLO`, `PING`. The EXE is the pipe server, the DLL connects and retries in
  the background — the EXE does not have to be open for the core to run.
- **CI** — GitHub Actions builds on every push, uploads a zip, auto-tags
  releases for `v*` tags and dev prereleases from `main`.

---

## Dependencies (deliberately minimal)

RobRush pulls **only three vcpkg ports**:

| Port | Purpose |
| :--- | :--- |
| `imgui` (+ `dx11-binding`, `win32-binding`) | Overlay GUI (DLL) **and** desktop GUI (EXE) |
| `minhook` | Function hooking |
| `spdlog` (`default-features: false`) | Logging (uses its **bundled fmt**) |

**What's NOT pulled — and why:**

- **`fmt`** — not needed. `spdlog` bundles its own fmt and we link `spdlog::spdlog`. This sidesteps a well-known MSVC build failure where the external fmt port doesn't pass `/utf-8`.
- **`nlohmann-json`** — not needed. Config uses a plain `key=value` INI file (`src/utils/config.cpp`).

---

## Architecture

```
RobRush/
├── .github/workflows/
│   ├── build.yml          CI: CMake + vcpkg + MSVC → zip → release
│   └── quality.yml        Source metrics
├── CMakeLists.txt         x64 build, MASM enabled, MSVC 2022
├── vcpkg.json             manifest deps (imgui, minhook, spdlog)
├── vcpkg-configuration.json   pins the vcpkg git baseline
├── docs/
│   └── OFFSETS.md         offsets system guide + calibration recipes
├── scripts/
│   └── example.lua        shipped sample script
├── src/
│   ├── app/               RobRush.exe — the modern desktop GUI
│   │   └── main.cpp       WinMain, D3D11+ImGui host, tabs, IPC handler
│   ├── injector/          RobRush.exe — manual-map engine
│   │   ├── injector.cpp   PE mapping, relocations, imports, entry call
│   │   ├── process.cpp    Process access, module enumeration
│   │   ├── syscall.cpp    SSN lookup, typed NT wrappers
│   │   └── syscall.asm    MASM stub (x64 syscall; ret)
│   ├── ipc/               Shared host ⇄ core protocol
│   │   ├── protocol.hpp   Pipe name, framing, message kinds (both targets)
│   │   ├── client.cpp     DLL side: connect, mirror console, run EXEC
│   │   └── server.cpp     EXE side: accept loop, dispatch to UI
│   ├── core/              RobRush.dll — the in-process executor
│   │   ├── dllmain.cpp    DLL_PROCESS_ATTACH → RobRush::Init
│   │   ├── core.cpp       Init flow: console → config → IPC → scan → hooks
│   │   ├── hooks.cpp      MinHook install, D3D11 Present, luau_load capture
│   │   ├── roblox.cpp     ScriptContext / TaskScheduler / DataModel
│   │   ├── console.cpp    Ring-buffer log + optional sink (IPC mirror)
│   │   ├── offsets.cpp    Central offsets registry (see docs/OFFSETS.md)
│   │   └── offset_scanner.cpp   Pattern scanners for Roblox internals
│   ├── unc/               UNC API surface
│   │   ├── lua.hpp        API struct + stack helpers
│   │   ├── lua_api.cpp    Luau C API resolution via pattern scanning
│   │   ├── environment.cpp    Environment init + ExecuteString
│   │   ├── unc_functions.cpp  ~80 UNC functions registered
│   │   ├── closure_utils.cpp  Implementation of the API surface
│   │   ├── fs.cpp         readfile / writefile / listfiles / … (sandboxed)
│   │   └── http.cpp       WinHTTP-backed http_request
│   ├── gui/               In-game ImGui overlay
│   │   ├── gui.cpp        Editor, script browser, console, settings
│   │   └── theme.cpp      Theme (reserved for future docking styles)
│   └── utils/
│       ├── memory.cpp     Pattern scan, VMT helpers
│       ├── config.cpp     INI config (key=value)
│       └── string_utils.hpp   UTF-8 / ANSI helpers
└── assets/                fonts, icons (optional)
```

### One process each, one pipe between them

```
┌────────────────────────────┐          ┌──────────────────────────────┐
│ RobRush.exe (GUI host)     │          │ RobloxPlayerBeta.exe         │
│  • Win32 window + ImGui    │          │  └─ RobRush.dll (manual map) │
│  • pipe SERVER             │◄────────►│      • pipe CLIENT           │
│  • injector (syscalls)     │   IPC    │      • D3D11 Present hook    │
│  • editor / console /      │          │      • luau_load capture     │
│    offsets / settings      │          │      • UNC API + overlay     │
└────────────────────────────┘          └──────────────────────────────┘
```

---

## UNC coverage

| Category | Count | Status |
|---|---|---|
| Core identity (`checkcaller`, `getidentity`, …) | 6 | ✅ |
| Environment (`getgenv`, `getrenv`, `getreg`, `getgc`) | 4 | ✅ / ⚠️ partial |
| Script compilation (`loadstring`, `require`, `getfenv`, `setfenv`, `getsenv`) | 5 | ✅ / ⚠️ partial |
| Metatable / closure (`getrawmetatable`, `hookmetamethod`, `hookfunction`, `newcclosure`, `iscclosure`, `islclosure`) | 6 | ✅ / ⚠️ partial |
| Namecall (`getnamecallmethod`, `setnamecallmethod`) | 2 | ⚠️ partial |
| Reflection (`getinstances`, `getconnections`, `firesignal`, …) | 12 | ⚠️ partial |
| Filesystem (`readfile`, `writefile`, `listfiles`, …) | 8 | ✅ full |
| HTTP (`http_request`, `request`) | 2 | ✅ full |
| GUI (`gethui`, `cloneref`) | 2 | ⚠️ partial |
| Language checks (`isluau`) | 1 | ✅ |
| Output (`print`, `warn`) | 2 | ✅ |

### About the ⚠️ partial ones

Functions that need **Roblox-version-specific internals** (the reflection /
introspection group) are implemented as safe stubs that log a warning and
return `nil` / an empty table. The executor keeps running — it just cannot
derive the underlying data until the corresponding offset is calibrated for
the current Roblox build.

That is how every real executor works: the Luau function signatures never
change, but the internal Roblox structure layouts do.

**RobRush has zero hardcoded offsets.** The central offsets system
(`src/core/offsets.cpp`) re-derives everything by pattern scanning at runtime,
validates every address against the module bounds, caches RVAs per Roblox
build version, and accepts manual overrides. Every entry that could not be
calibrated is reported as **UNKNOWN** — in the console, in the EXE's Offsets
tab, and by the function stubs themselves. See **docs/OFFSETS.md** for the
full guide and the recipe for calibrating a new build.

**Bundled dump profiles** (`assets/offsets/version-*.txt`) cover exact client
builds; the core picks the one matching the running install folder
automatically, and user dumps in `%APPDATA%\RobRush\offsets_profiles\` win
over the bundled ones:

| Profile | Offsets | Key values |
| --- | --- | --- |
| `version-dad5a61e875c45b3` | 1697 (full dump) | `FakeDataModel::Pointer = 0x940f410`, `RealDataModel = 0x1f8` |
| `version-52ce6b53b208434f` | bundled subset | `FakeDataModel::Pointer = 0x940d350`, `RealDataModel = 0x1f8` |

---

## Build

### Local (Windows, MSVC 2022)

```
git clone https://github.com/YOU/RobRush
cd RobRush
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -A x64
cmake --build build --config Release
```

Dependencies install automatically via vcpkg manifest mode. The build
produces `RobRush.exe` (GUI host) and `RobRush.dll` (core) — keep them in the
same folder.

### CI (GitHub Actions)

Push to `main` → workflow builds → artifact uploaded.

```
# .github/workflows/build.yml runs on every push
- vcpkg bootstrap (shallow, pinned commit)
- vcpkg install with VCPKG_CXX_FLAGS=/utf-8
- cmake configure + build
- verify outputs (RobRush.exe, RobRush.dll)
- package zip (+ README + scripts/example.lua)
- upload artifact
- (main) create dev prerelease
- (v* tags) create full release
```

**Download:**

- Every push to `main` → dev prerelease at https://github.com/YOU/RobRush/releases (tag `dev-<run-number>`)
- Tag `v1.1.0` → full release
- Any CI run → artifact under the run's "Artifacts" section

---

## Run

1. Start Roblox Player (`RobloxPlayerBeta.exe`) — or let auto-inject catch it.
2. Run `RobRush.exe` **as Administrator**. The modern window opens.
3. Open the **Injector** tab → **Inject RobRush.dll**. The status line flips
   to `CORE ATTACHED` once the core connects over IPC.
4. Write Luau in the **Editor** tab and hit **Execute** (or Ctrl+Enter), or
   pick a script from the **Scripts** tab.
5. The **Console** tab shows everything the core logs inside Roblox.
6. In-game, the overlay hotkey (default **INSERT**) toggles the same editor
   inside the game.

Settings live in `%APPDATA%\RobRush\config.ini`. Scripts live in
`%APPDATA%\RobRush\workspace\scripts\`. The offsets cache lives in
`%APPDATA%\RobRush\offsets\<build-version>.ini` (auto-generated; you can add
manual overrides — format in docs/OFFSETS.md).

---

## Notes on Hyperion / anti-tamper

Roblox's Hyperion anti-tamper blocks:

- Standard `CreateRemoteThread(LoadLibrary(...))` injection
- Unsignatured DLLs calling system APIs from `.text`
- Non-whitelisted modules in the target process

RobRush addresses this with:

1. **Manual mapping** — DLL never appears in `PEB->Ldr`. No filesystem footprint.
2. **Syscall stub in `.asm`** — direct syscall path that skips user-mode hooks. The `syscall; ret` instruction lives in `RobRush.exe`'s own `.asm`-generated section, not ntdll.
3. **Section permissions** — mapped image is RWX during the write phase, then re-protected per-section (`PAGE_EXECUTE_READ` for .text, `PAGE_READWRITE` for .data) at the end of map.
4. **Import resolution at map time** — the injector resolves all imports before the entry point runs.

The kernel syscall fingerprint (return address on the stack pointing into our module) is the residual. **v1.1 fix: indirect syscalls** — jump to ntdll's own `syscall; ret` gadget via a trampoline.

**For maximum reliability**, kernel-driver-based injection is the standard next step:

- Load a signed driver that hides its own memory region
- The driver performs the `NtCreateThreadEx` to trigger the DLL's entry point
- The DLL never appears in user-mode memory scans

---

## Config

`%APPDATA%\RobRush\config.ini` — plain `key=value` text:

```
# RobRush configuration
overlay_hotkey=45
editor_font_size=14
auto_execute_on_attach=0
scripts_folder=scripts
theme=dark
enable_console=1
http_timeout_ms=15000
editor_autosave=1
```

- `overlay_hotkey` — virtual-key code. `45` = INSERT, `36` = HOME, `116` = F5.
- `editor_font_size` — pixels
- `scripts_folder` — under the workspace
- `theme` — `"dark"` (only theme in v1.0)
- Booleans: `1`/`0`, `true`/`false`, `yes`/`no`, `on`/`off` all accepted.

Config is created on first launch, updated via the Settings tab, or edited
directly. Hotkey and folder changes apply on the next injection.

---

## IPC protocol

`\\.\pipe\RobRushIPC` — byte-mode duplex named pipe. Frames are
`[uint32 LE length][payload]`; the payload is UTF-8 text
`COMMAND\tfield\tfield...` (defined in `src/ipc/protocol.hpp`):

| Direction | Message | Meaning |
|---|---|---|
| DLL → EXE | `HELLO\t<version>` | sent once after connecting |
| DLL → EXE | `LOG\t<LEVEL>\t<line>` | mirrored console line (INFO/WARN/ERROR) |
| DLL → EXE | `STATUS\t<text>` | one-line core status |
| DLL → EXE | `OFFSETS\t<report>` | multi-line calibration report |
| DLL → EXE | `PING` | keepalive |
| EXE → DLL | `EXEC\t<script>` | execute Luau source (queued until a Lua state exists) |
| EXE → DLL | `REQOFFSETS` | ask for a fresh offsets report |
| EXE → DLL | `PING` | keepalive |

The EXE does not need to be running: the DLL client retries in the background
and stays fully usable through its own in-game overlay.

---

## Disclaimer

RobRush is an educational reverse-engineering project. Using executors
violates the Roblox Terms of Service and can result in account bans. Use it
on private/local servers and at your own risk. The authors take no
responsibility for misuse.
