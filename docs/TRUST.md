# Trust & antivirus warnings — read this before panicking

Windows Defender (and other AV engines) may flag the RobRush download as:

> *"This program is dangerous and executes commands from an attacker"* / `Trojan:Win32/...`

**This is a heuristic detection, not a confirmed trojan.** Here is exactly why
it happens, what is safe, and every option you have.

---

## Why the warning appears

RobRush is a Roblox executor. Its job is to:

1. Open the Roblox process with broad access rights (`OpenProcess`)
2. Write memory into it and map a DLL there (manual mapping, direct syscalls)
3. Start a thread inside it and hook functions

These three behaviors are **exactly** what classic malware does. Antivirus
engines cannot tell intent from behavior — a program that injects code into
another process is flagged by *heuristic/behavioral* signatures regardless of
what the code actually does. On top of that, RobRush ships **unsigned**
(no code-signing certificate), so Windows SmartScreen treats any download as
unverified.

Concretely:

| Factor | Effect |
| :--- | :--- |
| Manual-map injection + thread creation | Matches malware behavior signatures |
| No digital signature | SmartScreen "unknown publisher" reputation 0 |
| Downloaded from the internet (Mark of the Web) | Triggers full scan + warning |
| Low download reputation (new project) | Cloud heuristics err on the side of blocking |

No legitimate executor (Delta, Synapse, Krnl, Fluxus, …) escapes this either —
they are all flagged until they buy EV code-signing certificates and build
reputation over months.

---

## How to verify you have the REAL RobRush build

Every CI build publishes an official checksum next to the zip:

1. Download the release from **this repository's Releases page only**.
2. In the release, open **`SHA256SUMS.txt`** — it contains the official hash.
3. In PowerShell, from your Downloads folder:
   ```
   certutil -hashfile RobRush-<sha>.zip SHA256
   ```
4. Compare with `SHA256SUMS.txt`. Match = the zip is byte-for-byte what this
   project's CI produced, untouched.

Never download RobRush from re-uploads, Discord links, or file-sharing sites —
those are the ones that actually contain malware.

You can additionally upload `RobRush.exe` / `RobRush.dll` to VirusTotal and
look at the engines: detections will read like `Generic/Suspicious/Heuristic`
behavior names. A **real** info-stealer is detected with concrete family names
(RedLine, Lumma, etc.) by nearly all engines.

---

## Restoring / running it

**Windows SmartScreen** (blue popup "Windows protected your PC"):

1. Click **More info**.
2. Click **Run anyway**.

**Windows Defender** quarantined the file:

1. Windows Security → Virus & threat protection → **Protection history**.
2. Find the RobRush entry → **Actions → Restore**.
3. Before re-running, add an exclusion so it is not re-flagged:
   - Virus & threat protection settings → **Exclusions → Add an exclusion**
   - Select **Folder** and choose the folder you extracted RobRush into.

**Third-party AV** (Kaspersky, Avast, …): each has an equivalent
"exclusions/exceptions" list — add the extracted folder, restore the file from
its quarantine.

> Keep the exclusion scoped to the RobRush folder only. Never exclude
> system-wide or turn off protection entirely.

---

## Reporting the false positive (makes it stop for everyone)

Submit the two binaries to the vendor so they whitelist future builds:

- **Microsoft**: https://www.microsoft.com/wdsi/filesubmission
  (choose "Software developer", sign in, submit `RobRush.exe` + `RobRush.dll`)
- **VirusTotal**: after scanning, use "Send to analysis vendors" on the
  detection page.

---

## The permanent fix: code signing

The only complete cure is a **code-signing certificate**:

1. Buy an OV certificate (~$100–300/yr) or an EV certificate (~$300–500/yr,
   gives instant SmartScreen reputation) from DigiCert, Sectigo, SSL.com, etc.
2. Sign at release time — the CI already produces the artifacts, so the
   signing step is one call:
   ```
   signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 /f cert.pfx /p <password> RobRush.exe
   ```
3. Keep the `.pfx` in GitHub Secrets (never in the repo).

Once signed, the "unknown publisher" warning disappears and AV engines stop
generic-flagging the binaries within a few weeks of reputation building.

---

## What RobRush does NOT do

For the record, the shipped binaries:

- Do **not** connect to any server on their own (HTTP requests only run when a
  *script you execute* calls `http_request`)
- Do **not** read credentials, browser data, wallets, or files outside the
  sandboxed workspace `%APPDATA%\RobRush\`
- Do **not** persist: nothing is written to autostart, services, or scheduled
  tasks; closing Roblox ends the injected core
- Are built **entirely from the source in this repository** by GitHub Actions —
  the full pipeline is public and re-runnable; no binary is uploaded by hand

The entire source is available for audit; the injection path is
`src/injector/injector.cpp` (~350 lines) and the in-process core entry is
`src/core/core.cpp`.
