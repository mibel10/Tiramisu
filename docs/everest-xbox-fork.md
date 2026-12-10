# Everest on Xbox Tiramisu (fork notes)

Goal: run Celeste with Everest (the Celeste mod loader) on an Xbox One /
Series console through Tiramisu in Dev Mode, and add an on-console
Everest installer tab that actually installs it.

Everest is MIT (https://github.com/EverestAPI/Everest) and Tiramisu is MIT
(https://github.com/xanstomper/Tiramisu). This fork only adds loader /
installer plumbing; it ships no game content.

## The version wall (why the tab pins a 2023 release)

Everest changed what `main.zip` contains:

| Everest release | MiniInstaller target | Runs under Mono 6.8? |
|---|---|---|
| `stable-1.4436.0` and older (2023-11-18) | .NET Framework 4.5.2 (`net452`) | **Yes** — checks for Mono 5+ |
| `stable-1.4465.0` and newer (latest is 1.6722.0) | .NET 7, then .NET 8 | **No** — prints "MiniInstaller is unable to run under mono!" |

The modern payload is not a drop-in loader: it has no root `Everest.dll`
or `everest.yaml`, and `MiniInstaller` rewrites Celeste to .NET
(`Celeste.dll` + apphost). Extracting it and launching Celeste can never
work on Tiramisu, and the preloader has nothing to load. The tab therefore
pins the last Mono-compatible release:

```
https://api.github.com/repos/EverestAPI/Everest/releases/tags/stable-1.4436.0
```

Its `main.zip` is a real .NET Framework installer: `MiniInstaller.exe`,
`MiniInstaller.exe.config`, `Celeste.Mod.mm.dll`, `MonoMod.exe`,
`Mono.Cecil*.dll`, FNA and the native libs. That installer supports Mono 5+
and patches `Celeste.exe` in place.

## How the install works

1. The tab resolves the pinned release JSON and picks its `main.zip`.
   GitHub's REST API answers 403 to requests without a `User-Agent`, so
   the download helper sets `Tiramisu-Everest-Installer/1.0` before its
   first GET. The asset lookup accepts GitHub's pretty-printed JSON
   (`"browser_download_url": "…"`, with a space after the colon); matching
   the minified spelling only found no asset on the real response.
2. `main.zip` is downloaded to `LocalState\everest-main.zip` and
   `everest_extract_zip` unpacks it into the chosen Celeste folder
   (single wrapper folder unwrapped, traversal entries rejected).
3. The tab runs `MiniInstaller.exe` under the embedded Mono 6.8 through
   `trt_mono_run_tool` with the game folder as the working directory.
   The legacy installer:
   - backs `Celeste.exe` (and `.pdb`/`.config`) up into `orig\`,
   - runs MonoMod over `orig\Celeste.exe` to produce the patched in-place
     `Celeste.exe` with `Celeste.Mod.mm.dll` as the loader,
   - writes `miniinstaller-log.txt` and `Mods\`.
4. Success is proven by the applied layout, not by the installer merely
   exiting: `orig\Celeste.exe` plus `Celeste.Mod.mm.dll` next to a
   `Celeste.exe` that differs from the backup, and no `Celeste.dll` (.NET
   rewrite). The difference matters because `Backup()` copies the exe
   before MonoMod patches it; an aborted install otherwise leaves the same
   three files and would be reported as working Everest.
5. **Restart Tiramisu.** Mono is one-shot per process (it cannot be
   re-initialised after `mono_jit_cleanup`), so the installer run consumes
   the runtime. The result line says so and the tab's A button becomes
   "Restart Tiramisu", which calls `CoreApplication::RequestRestartAsync`.
   The offer stays even when the installer fails, because the runtime is
   consumed from `mono_jit_init` onward and a retry needs a fresh process.
   Launching Celeste without restarting fails with that message instead of
   a second, unsafe `mono_jit_init`.
6. After the restart, Celeste launches normally. The patched exe loads
   `Celeste.Mod.mm.dll` itself; no `Everest.dll` preloader is needed for
   this layout.

## Recovery and rollback

- A missing `Celeste.exe` is restored automatically from `orig\Celeste.exe`
  before the installer downloads, so a crash between MonoMod's delete and
  move can simply be retried. An existing exe is never overwritten.
- `orig\Celeste.exe` is the untouched original: `Backup()` copies the exe
  there before MonoMod patches it. If the install fails or Celeste stops
  booting, copy `orig\Celeste.exe` back over `Celeste.exe`, delete a
  `Celeste.dll`/apphost left by a modern .NET attempt, and restart
  Tiramisu. The tab returns to "Ready to install"/"Not installed" once the
  patched exe no longer differs from the backup.
- `miniinstaller-log.txt` in the game folder is the installer's own log.
  Attach it (plus `LocalState\tiramisu.log`) when reporting a failed run.
- Extraction is console-aware. macOS/Linux natives (`.dylib`,
  `lib*.so*`) are skipped, and an existing `FNA.dll` / `FNA3D.dll` /
  `FAudio.dll` / `SDL2.dll` / `libtheorafile.dll` is kept: the host hands
  its D3D11 device to the FNA3D compiled into Tiramisu, and the game's
  runtime DLLs are the ones that stack was built against. The installer
  payload and loader (`MiniInstaller.exe`, `Celeste.Mod.mm.dll`, MonoMod/
  Cecil) are always refreshed from the pinned zip, so a stale payload from
  another Everest release can never be run.

## What this fork adds

| Area | Change |
|---|---|
| `src/host/everest_install.{h,cpp}` | Portable core: pinned legacy tag/URL, real GitHub JSON asset parsing (whitespace-tolerant), applied-install detection (`orig\Celeste.exe` + `Celeste.Mod.mm.dll`, or root `Everest.dll`/`everest.yaml`), modern-layout detection (`Celeste.dll`), installer presence/kind helpers, version parsing, and zip extraction with zip-slip protection and single-folder unwrapping. A bare `MiniInstaller.exe` is a payload, never "installed". |
| `src/trt/mono_host.{h,cpp}` | `trt_mono_run_tool`: runs a managed tool with no FNA backend/window, `CWD` = the exe's folder. Adds a one-shot runtime guard so a second managed run after cleanup fails with a clear restart message. |
| `src/host/main.cpp` | Wires the tab: pinned release lookup, download, extraction, installer run, marker verification, progress text, and the restart handoff. Fresh Everest installs reach the Mono preloader/config even when no Tiramisu mod is armed. A modern .NET layout is refused before download; side-loaded Celeste folders are found by `Celeste.exe`. |
| `src/host/ui.{h,cpp}` | **Everest** dashboard tab: lists Celeste installs with state (`Not installed`, `Ready to install`, `Needs the Mono installer`, `Modern .NET Everest — not bootable`, `Installed`), A = install/update (or restart after an install attempt), B = Home. |
| `src/host/mod_manager.cpp` | `classify_mod_entry` recognises Everest content (`everest.yaml`, `Everest.dll`, `MiniInstaller.exe`) as loader kind `everest`. |

## Celeste stability

- The released Tiramisu build has a known Celeste audio crash (XAudio2
  bridge read bits-per-sample from the wrong WAVEFORMATEX word). It is
  fixed on `master` (`docs/troubleshooting.md`); build this fork from
  `master` so the fix is included.
- `fsb_decode` stays off by default (`src/host/settings.h`), avoiding the
  console FSB5 decode path that heap-corrupted on Series S. The Celeste
  auto-profile opts in deliberately (`src/host/settings.cpp`).
- The D3D11 request list is capped by the console generation: the One
  family asks for 11_0 (GCN 1.1), never 11_1. `retry_d3d11_without_11_1`
  covers older runtimes that reject an 11_1-first list. Both are
  offline-tested (`console_detect`).
- Remaining crashes cannot be diagnosed without the console log:
  Device Portal -> LocalAppData -> Tiramisu -> `LocalState\tiramisu.log`
  (plus `LocalState\crash` bundles when crash reports are enabled).

## CS:GO

Counter-Strike: Global Offensive ships a 32-bit x86 executable
(`csgo.exe`). On console, 32-bit native compat is dead
(`docs/03-evidence.md:81`: `ljmp 0x23` -> 0xc0000005, CS stays 0x33), and
the in-tree x86-32 JIT has no 32-bit title with a console completion
artifact. CS:GO also needs Steam DRM and VAC. It cannot open today, and a
real fix means bringing a full Source-engine title up on the experimental
PE32 path first. CS2 is a 64-bit Source 2 title and is the better
candidate on this runtime.

The preflight now names this shape instead of reporting "no known
blocker": a PE32 image with Steam files (`steam_api.dll` /
`steam_api64.dll` / `steamclient64.dll`) sets `TRT_PRE_X86_STEAM`, the
shelf badge says the title "is a 32-bit Steam title, which this console
build can't run", and `.tiramisu/profile.json` records the `x86_steam`
code. Plain PE32 titles keep the experimental x86 path and only carry the
advisory note. `tools/game-stage.py` refuses the same shape before
copying (unless `--force-32bit`), so a multi-GB upload does not end at a
blocked badge.

## Verification status

- `tests/test_everest_install.cpp` (registered in `tools/build-test.sh`)
  builds and runs on this machine: **55 passed, 0 failed** — legacy
  payload extraction/unwrapping, "payload is not installed" regression,
  applied legacy and yaml detection, modern .NET layout refusal, version
  parsing, zip-slip traversal refusal, console-safe extraction (existing
  runtime DLLs kept, macOS/Linux natives skipped), the mod manager
  classifying Everest content as loader kind `everest`, and `main.zip`
  selection from both the minified fixture and GitHub's real
  pretty-printed API response (checked separately against the actual
  pinned release JSON: 9,233 bytes -> `stable-1.4436.0/main.zip`).
- **MSVC/UWP compile check (real host toolchain):** MSVC 19.51 (VS 18
  Community) + Windows SDK 10.0.26100, x64, `/std:c++20`, with
  `WINAPI_FAMILY=WINAPI_FAMILY_APP`, `TIRAMISU_UWP_HOST`, `UNICODE`,
  `NOMINMAX` and the C++/WinRT SDK include path. Exit code 0 for
  `src/trt/engine_synthesizer.cpp`, `src/host/launch_verdict.cpp` and
  `src/host/main.cpp`; `src/host/everest_install.cpp` and
  `src/host/mod_manager_vfs.cpp` also compile under the same UWP flags
  (`EVEREST_UWP_OK`), and the Everest core additionally builds with
  `g++ -std=c++17 -Wall -Wextra`.
- **Not yet done:** the full host link needs the Linux-built UWP Mono static
  library plus FNA/FAudio (`tools/build-host.sh`), and on-console behaviour
  (download, MiniInstaller run, Celeste boot) is unproven until deployed to
  a Dev Mode console. Run the full gate before shipping.
