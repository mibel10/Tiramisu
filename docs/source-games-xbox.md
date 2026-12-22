# Source 32-bit games on Xbox (Half-Life 2 / Portal 2)

> Fork branch: `xbox-source-32bit`. Status: **plan + first-contact checklist**.
> Nothing here is console-verified yet. The official Tiramisu docs mark PE32
> (x86-32) as experimental and the Xbox One family as untested on hardware —
> this document is the runbook for changing that, one named blocker at a time.

## Targets

| Game | Steam AppID | Binary | Engine | Graphics | Preset |
|---|---|---|---|---|---|
| Half-Life 2 | 220 | `hl2.exe` (PE32) | Source | D3D9 | built-in (#2) |
| Portal 2 | 620 | `portal2.exe` (PE32) | Source | D3D9 | **fork addition** (#25) |

Both games must be owned on Steam and signed in through Tiramisu's Steam tab
or already present in the library folder. Tiramisu does not bypass DRM.

## Console prerequisites

1. Xbox Dev Mode active; Dev Home → Settings → **"Treat UWP apps as games by
   default" ON** (5 GB budget instead of 1 GB).
2. Install `Tiramisu.msix` (v0.2.54.0 or fork build) via Device Portal.
   `.cer` only matters for the CLI installer.
3. Transfer the games with one of:
   - **Steam tab** in Tiramisu (QR sign-in) — downloads the depot on-console;
   - **USB drive** with folders in `Games/` or `TiramisuGames/` at the root;
   - **LAN dashboard** (`http://<xbox-ip>:9127`) when PC and console share a network.
4. No mods, no third-party DLLs in the game folder during first contact.

## Per-title profiles (`tiramisu.profile.ini`)

Place next to the game executable (or in the title folder). Keys override the
built-in preset.

Half-Life 2 (`hl2/tiramisu.profile.ini`):

```ini
default_input=pad2kbm
launch_args="-game hl2 -condebug -novid -w 1280 -h 720"
frame_rate_cap=30
```

Portal 2 (`portal2/tiramisu.profile.ini`):

```ini
default_input=pad2kbm
launch_args="-novid -condebug -w 1280 -h 720"
frame_rate_cap=30
```

On Series S/X try `frame_rate_cap=60` (or `0`). `pad2kbm` maps the right
stick to mouse and triggers to clicks; the phone remote trackpad at
`/controls` is the alternative.

## Diagnostic ladder (first contact)

Launch, then collect `LocalState\tiramisu.log`, `LocalState\crash\*` and a
screenshot through the web dashboard or Device Portal. Classify the stop:

1. `PE32` image load / mapping failure (named: `NO_BASE`, `SECTION_BOUNDS`).
2. PE32 interpreter stop (opcode / import / address named in the log).
3. CRT → `WinMain` never entered.
4. Window creation / message pump.
5. D3D9 device creation (`d3d9.dll` bridge path).
6. First `Present` (black screen vs. menu frame).
7. VGUI2 menu rendered.
8. Map load (`maps/*.bsp`, VFS/mmap streaming).
9. Gameplay + audio (Miles `mss32.dll`, Bink cutscenes).

Each stop becomes a fork issue/commit with the log line as evidence.

## Build from the fork (Linux)

See `tools/setup-linux.sh` (installs distro packages and checks the external
toolchain: `clang-19`, `lld-link`, `xwin`, `makemsix`, `osslsigncode` and the
`uwp-crossbuild` wrapper).

```bash
export TRT_JOBS=2          # 4 GB RAM laptop: keep 1-2 and add 8 GB swap
tools/build-test.sh        # official gate — the only valid test
tools/build-host.sh        # UWP host image
tools/release.sh           # signed Tiramisu.msix
```

Known external dependency: `build-host.sh` requires the `uwp-crossbuild`
wrapper (default `~/gow-uwp/ref/uwp-crossbuild`, override with
`UWP_CROSSBUILD`). It is not shipped in this repository; obtain it before
attempting the host build.
