# Tiramisu — Supported Games

> Complete list of games Tiramisu supports, including the built-in title tweak /
> preset database (`settings_title_preset_ini` in `src/host/settings.cpp`) and
> titles with console-verified evidence. Presets are applied automatically on
> detection and act as verified baselines; a game-root `tiramisu.profile.ini` or
> user profile override always takes final precedence.
>
> Per-game tweaks live in `docs/game-profiles.md`. Console evidence lives in
> `docs/title-matrix.md`.

## Tier legend

| Tier | Meaning |
|------|---------|
| **S** | Boots, runs sustained, playable with controller |
| **A** | Boots to pump, exits cleanly |
| **B** | Boots to window/D3D, dies during init (named gap) |
| **C** | Loads PE + DllMains, fails before window |
| **X** | Permanent exclusion |

## Console-verified / measured titles

| Game | Status | Notes |
|------|--------|-------|
| RACCOIN | Tier S [XBOX] — fully playable | Menu + full run (Round 8/15); 7.2 s capture |
| Celeste v1.4.0.0 | Tier S [XBOX] — playable | Title, menu, Chapter 1 gameplay. Audio is broken on the released build (loud noise, then the app crashes) — fixed on main, ships in v0.2.46.0. This fork also fixes the shared-D3D11-context race that killed Celeste when the overlay opened (compile-verified, console re-proof pending). |
| Cuphead | Tier S [XBOX] — playable | Menu, tutorial, overworld, Forest Follies at 1280×720 |
| Ultra Pool | Tier A | Full lifecycle, exits cleanly |
| God of War (PC) | Tier A (renders) | Opening forest across four boots; menu/gameplay not yet reached |
| Sekiro | Tier C (boots) | Guest entry invoked; no visible game frame yet |
| Go Next! Demo | Tier C (offline) | Reaches UnityMain2, dies in SEH unwinding |
| OrTMM | Tier C (offline) | Boots through CRT + WinMain, EH livelock |

## Built-in title tweak & preset database (24 titles)

These have a config preset applied automatically on detection. A preset is not a promise the game works — see the console-verified table above.

| # | Game | Steam AppID | Engine | Per-game tweaks |
|---|------|-------------|--------|-----------------|
| 1 | Half-Life | 70 | GoldSrc | `default_input=pad2kbm`, `launch_args="-game valve -soft -condebug -novid -w 1280 -h 720"` |
| 2 | Half-Life 2 | 220 | Source | `default_input=pad2kbm`, `launch_args="-game hl2 -condebug -novid"`, `frame_rate_cap=0` |
| 3 | Portal | 400 | Source | `default_input=pad2kbm`, `launch_args="-game portal -condebug -novid"` |
| 4 | Garry's Mod | 4000 | Source | `default_input=pad2kbm`, `launch_args="-condebug --single-process --no-sandbox"` |
| 5 | Super Fancy Pants Adventure | 668210 | Adobe AIR | `default_input=controller`, `frame_rate_cap=60` |
| 6 | 20XX | 322110 | Adobe AIR | `default_input=controller`, `frame_rate_cap=60` |
| 7 | Ghost of Tsushima | 2215430 | D3D12 modern port | `launch_args="-nolauncher"`, `texture_quality=2`, `memory_budget_mb=5120`, `frame_rate_cap=30` |
| 8 | Marvel's Spider-Man Remastered | 1817070 | D3D12 modern port | `launch_args="-nolauncher"`, `memory_budget_mb=5120` |
| 9 | Fears to Fathom - Scratch Creek | 4121170 | Unity (D3D12) | `launch_args="-force-d3d12"` |
| 10 | RV There Yet? | 3949040 | Unreal Engine | `launch_args="-dx11"` |
| 11 | Cheese Rolling | 3809440 | Unity x64 | `frame_rate_cap=60` |
| 12 | Lethal Company | 1966720 | Unity x64 | `frame_rate_cap=60` |
| 13 | R.E.P.O. | 3241660 | Unity x64 | `frame_rate_cap=60` |
| 14 | Gang Beasts | 285900 | Unity x64 | `default_input=controller`, `frame_rate_cap=60` |
| 15 | MECCHA CHAMELEON | 4704690 | Unity x64 | `frame_rate_cap=0` |
| 16 | Factorio | 427520 | Custom native (D3D11) | `frame_rate_cap=60`, `default_input=controller` |
| 17 | The Long Drive | 1017180 | Unity x64 | `texture_quality=2`, `memory_budget_mb=4096` |
| 18 | Transience | 2124100 | Unity x64 | `texture_quality=2`, `memory_budget_mb=4096` |
| 19 | Dead as Disco | 3763830 | Unity x64 | `frame_rate_cap=60` |
| 20 | Muck | 1625450 | Unity x64 | `frame_rate_cap=60` |
| 21 | RACCOIN | — | Unity 6 IL2CPP (D3D11) | `memory_budget_mb=4096`, `os_build=19045`, `frame_rate_cap=60` |
| 22 | Celeste v1.4.0.0 | — | XNA / Mono (FNA3D) | `fsb_decode=1`, `default_input=controller` |
| 23 | Cuphead | — | Unity (D3D11) | `default_input=kbm`, `resolution_scale=100` |
| 24 | Ultra Pool | — | Godot 4.3 + GodotSteam (Vulkan) | `frame_rate_cap=60`, `resolution_scale=100` |

## Additional supported / in-progress titles

| Game | Status | Notes |
|------|--------|-------|
| John Gleep | Boots to menu + in-game | Rendering/texture/shader errors remain |
| Breath of the Wild (BotW native recomp) | Corpus / experimental | Bundled under `corpus-local/botw-native`; not a standard Win32 guest |

## Excluded / not supported

- PE32 (x86-32) titles — experimental via the in-tree JIT; no console completion artifact yet. A 32-bit title that also ships Steam files (`steam_api.dll` / `steam_api64.dll`) is refused by name (`x86_steam`) because the Steam shim here is the 64-bit ABI; CS:GO is that shape and also needs Steam DRM/VAC, so CS2 (64-bit Source 2) is the realistic alternative. The CS2 profile targets 60 fps at a 50% render scale (dynamic scaler floor 35%) with the lowest texture tier, and maps the pad to keyboard/mouse; Source 2 stays on D3D11 and gets no Source 1 launch switches.
- ARM64 guests, kernel anti-cheat (EasyAntiCheat/BattlEye), Xbox GDK/GameOS packages.
- Heavy desktop productivity suites (After Effects, DaVinci Resolve).

---

Titles with a preset or verified evidence: **30** (24 built-in presets + 6 measured/in-progress). Only the console-verified table above is tested working — a preset does not mean the game boots.

Generated from `src/host/settings.cpp` (`settings_title_preset_ini`) and `docs/title-matrix.md`.
