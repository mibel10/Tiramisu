# Changelog

## [0.2.5.12] — Cuphead rendering and input

- Fix D3D11 presentation state isolation, DXBC signature blobs, and the Win32 window sizing sequence used by normal Play.
- Synchronize XInput packet numbers with controller state changes.
- Publish the signed standard package verified with Cuphead at 1280×720 on Xbox Series S.

[Complete 0.2.5.12 notes](docs/releases/0.2.5.12.md)

## [0.2.5.1] — Dashboard preview, circular imports, and render diagnostics

- Restored and packaged the standalone controller-friendly dashboard preview.
- Integrated two-phase PE64 dependency loading and tested mutually importing
  DLLs and load rollback.
- Added D3D11 backbuffer identity and output-mask counters to the render report.
- Updated contributor and release documentation and removed internal prompt files.

[Complete 0.2.5.1 notes](docs/releases/0.2.5.1.md)

## [0.2.5.0] — USB and Device Portal imports, loader and middleware updates

- Added automatic USB discovery improvements and the Device Portal
  `LocalState/TiramisuGames` drop folder for unpacked games, disc images,
  and automatically imported ZIPs. Updated the beginner tutorial for all
  transfer paths.
- Added requester-aware dependency reports, on-demand root DLL loading for
  disc images, PE32 module and TLS work, and expanded Windows API coverage.
- Integrated the host refactor, FMOD and Wwise codecs, EOS and Galaxy
  fallback bridges, PE32 ABI additions, and state-preserving D3D11 blit.
  Added DirectStorage queues and broader rendering, input, and console
  diagnostics.
- Improved Steam install readiness, dashboard settings, atomic file uploads,
  and original Xbox One-family profiles. Recorded Series S evidence with the
  exact build and unreached milestones for each tested game.

The [complete 0.2.5.0 release notes](docs/releases/0.2.5.0.md) include setup,
all subsystems, known limitations, the commit history, and a file inventory.

## [0.2.4.12] — Steam Zstd chunks
- **Zstd-compressed Steam depot chunks now decode on Xbox.** The downloader
  understands Valve's `VSZa` container (8-byte magic + CRC header, inner Zstd
  frame, 15-byte `zsv` footer) and links the bundled decoder-only Zstandard
  1.5.6 library, so no external DLL is needed. This fixes newer depots that
  previously stopped with `unsupported Steam chunk codec VSZa (zstd not
  bundled on Xbox)`, including Bloons TD Battles and Terraria (both verified
  live) and BAPBAP.
- **Verified live on 0.2.4.12:** Bloons TD Battles (98.9 MB) and Terraria
  (766.7 MB) both downloaded through the `VSZa` path and reached `Ready to
  Play`; both had stopped at the first Zstd chunk on 0.2.4.11.
- The existing LZMA `VZa`, PKZip, and uncompressed chunk paths are unchanged.
- Added `docs/xbox-one-family.md`: hardware/API support map and acceptance
  matrix for Xbox One, One S and One X (untested targets).

## [0.2.4.11] — console verification
- **Steam depot download now works on Xbox Series S (live hardware proof).**
  HoloCure - Save the Fans! (app 2420510, depot 2420511) downloaded
  350,567,919 bytes (334.3 MiB) through CM PICS + per-CDN token, extracted to
  `LocalState\games`, and appeared on the TV shelf as `x64 D3D11 Ready` with
  status `Ready to Play`. Peggle Extreme (app 3483, depot 3484) also
  downloaded its 23,356,380-byte depot and reported `Ready to Play`; both logs
  show nonzero manifest request codes and no CDN 401.
- **Steam manifest authorization fixed:** the manifest request code is now
  requested from the CM with the unified
  `ContentServerDirectory.GetManifestRequestCode#1` service call instead of
  the WebAPI GET that returned an empty code. The public branch omits
  `app_branch`, matching SteamKit, because sending `"public"` is treated as a
  branch mismatch. Without a valid code the CDN returns HTTP 401.
- **Per-host CDN auth tokens:** each selected content server now gets a
  `ContentServerDirectory.GetCDNAuthToken#1` token, which is appended to
  manifest and chunk URLs as `?token=`. CDN URLs use the server's `vhost`
  (the host SteamKit uses for content requests) instead of the edge `host`,
  and manifest/chunk failures now log the token state.
- Prior fixes landed on the way: stack-lifetime crash in CM WebSocket
  callbacks, PICS appinfo field numbers, brace-depth depot parsing, CM unified
  manifest-request-code + per-host CDN auth token, vhost URLs, and Adler-32
  chunk verification. No DRM bypass; games you own only.

## [0.2.4.8]
- **Steam depot chunk verification fixed:** the downloader compared a SHA-1 of
  the decrypted plaintext with the manifest's chunk ID, but that ID is the CDN
  address and does not hash the plaintext, so every title failed at its first
  chunk with "chunk SHA-1 verification mismatch". Chunks are now checked against
  the manifest's Adler-32 (zero seed) and uncompressed length, matching Steam's
  `DepotChunk` contract, with the compressed length checked before decryption.
- **VZ chunk footer parsing fixed:** the decompressed size is the four bytes
  before the trailing `zv` marker, not the last four bytes, and the LZMA stream
  ends before the 10-byte footer.
- **Manifest request code parsing:** accept the code as either a JSON string or
  a number.

## [0.2.4.2]
- **Steam depot discovery fixed:** `ClientPICSProductInfoRequest` supplies a
  source job ID so the CM associates the response with the request, and reads
  appinfo from the response `apps` message. (`apps` is field 2; field 1 is
  `packages`, so the previous "wrong field" diagnosis was backwards.)

## [0.2.4.1]
- **Steam download crash fixed on console:** the CM WebSocket `MessageWebSocket`
  callbacks captured a stack-allocated session that was destroyed before the
  delegates were; the session is now shared and keept alive by its callbacks.
- **Steam appinfo parsing rewritten:** scan the `depots` block by brace depth,
  keep only Windows-eligible depots (ignore Linux/macOS-only and redist), and
  choose the largest public manifest. Console test with HoloCure (2420510) no
  longer crashes and no longer reports "no Windows depot found" for every title.

## [0.2.4.0]
- **Pre-launch PE compatibility badges (`/games` & TV UI):** Dashboard scans every game executable (`x64` vs unsupported `32-bit x86`, D3D11/D3D9/Vulkan/OpenGL/D3D12, EasyAntiCheat/BattlEye detection) and flags unsupported builds clearly before launch. Xbox GDK/GameOS console payloads (`MicrosoftGame.Config`, `gameos.xvd`, `xgameruntime`) are now flagged as unsupported instead of looking like D3D11 games.
- **One-click Save Backups & Restore (`/api/backup-saves`, `/api/restore-saves`):** Download or restore `drive_c`, `profiles`, and `settings.ini` as a `.zip` directly from the LAN dashboard before Dev Mode package updates wipe `LocalState`.
- **One-click Debug Bundle (`/api/debug-bundle`):** Export `tiramisu-debug-bundle.zip` (`tiramisu.log`, `settings.ini`, crash reports, PE compatibility summary) for fast GitHub bug/compatibility reports.
- **Mobile & Safari Folder Upload Guidance (Issue #1):** Detect unsupported `webkitdirectory` pickers on mobile browsers and guide users cleanly to `.zip` upload or Xbox USB drives.
- **KBM edition preserved in every release:** `tools/release.sh` builds and packs both `Tiramisu.msix` + `dev.cer` (public `Xan.Tiramisu`) and `Tiramisu-EdgeSpoof.msix` + `edge-dev.cer` (experimental Edge identity for Xbox hardware-mouse passthrough). The Edge/KBM artifact is never dropped from the release; `tools/pack.sh EDGE_SPOOF=1` now actually stages, signs, and verifies it again (the support had regressed out of pack.sh).
- **Documentation & Community Templates:** Added Windows/browser Xbox Device Portal install guide, Game Compatibility & Bug Report `.github/ISSUE_TEMPLATE` forms, and scope FAQ in `README.md`.

## [0.2.3.9]
- **Obsidian & Champagne UI + XMB Silk Waves:** Rebuilt Direct2D/D3D11 console UI with 4-card widescreen cinema shelf, 1920px HD Steam hero banners, 0.34s hero crossfades, animated 5-ribbon XMB wave background, procedural XAudio2 UI SFX, and 2-step safe game uninstall.
- **HD Boot Animation & Chrome App Branding:** Added `1280x720 @ 24 fps` stereo startup animation (`boot_anim.tanim`), transparent metallic chrome icon (`package/branding/logo.png`), and `#000000` splash handoff.
- **Xbox Storage & Transfer Reliability:** Initialized `LocalState\games` and `LocalState\incoming` at boot, preserved USB drive games across rescans, hardened `/api/download-url` (`.zip` + `.iso/.bin/.img`), and auto-persisted Steam AppIDs.
- Fixed Celeste (managed XNA titles) crashing with `Could not load Microsoft.Xna.Framework.Game`: package FNA substitute assemblies into `<install>/fna` in `tools/build-host.sh` and default Mono's `assemblies_path` to them in `src/trt/mono_host.cpp`.
- Added DirectStorage (`dstorage.dll`, `dstoragecore.dll`), Bink 2 (`bink2w64.dll`, `binkw64.dll`), Oodle (`oo2core_*`), and geo/locale bridge stubs, plus `tools/auto-compat.py`.

Format: [Keep a Changelog](https://keepachangelog.com/). Versions follow the
AppxManifest `Version` field (`Major.Minor.Patch.Build`).

## [Unreleased]

### Added
- Compat scoreboard (`tools/compat-scoreboard.py`, wired into
  `tools/build-test.sh`): parses `docs/SUPPORTED_GAMES.md` into measured
  tier counts (currently 8 verified: S=3, A=2, C=3), preset count, and
  exclusion count, with `--json`/`--check` modes and unit tests. This is
  the coverage denominator for the compatibility roadmap.
- Vulkan backend sync/bind dirty tracking (`src/host/vk_backend.hpp`):
  buffer re-syncs with identical content now skip the GPU upload and
  shadow copy entirely; changed uploads trim to the differing byte range
  for plain buffers; CB slice binds reuse the slice buffer when the guest
  buffer slice is unchanged (monotonic content versions, incl.
  buffer-to-buffer copies) instead of Map+memset+memcpy per draw; the
  dynamic-CB Map path skips the full memset when the copy fills the buffer.
- MinGW CRT startup surface in the msvcrt bridge: `__main`, `_commit`,
  `_initialize_narrow_environment`, `_configure_narrow_argv`,
  `__get_errno`, and `_set_invalid_parameter_handler`/`_invalid_parameter`
  (registered in both CRT tables; 372 → 379 exported names).
- Offline console pipeline rehearsal: `tests/py_tools/fake_portal.py` (TLS, CSRF,
  basic auth) + `tests/py_tools/test_console_e2e.py` (install → upload →
  rerun-skip → launch → proof, plus error paths).
- Generated title matrix: `tools/title-matrix.py` (`--check`) +
  `docs/proof/titles.json`, with `<!-- title-matrix:measured -->` markers in
  `docs/title-matrix.md`. `console.py proof` now points at `proof.json` +
  the generator.
- FSB5 hardening: `trt_fsb5_header_sane` / `trt_fsb5_sample_sane` envelope
  checks, 64-bit name-table compare, `bad_alloc` guards in `fsb_parse` and
  `get_decoded`. Offline `tests/test_fsb5_sanity.cpp` (15 checks) wired as
  build-test §43c.
- Console-usable FSB5 toggle: `fsb_decode` setting (ini key + per-game
  `tiramisu.profile.ini`), pushed from `main.cpp` via `trt_fsb5_set_console_decode`.
- `game-stage.py --set KEY=VALUE` for per-game ini + `settings` in `staging.json`.
- `docs/known-issues.md`, `docs/troubleshooting.md`, `docs/crash-reporting-plan.md`.
- Everest tab: an on-console installer for Celeste's Everest mod loader
  (`src/host/everest_install.cpp`, `ui.cpp`, `main.cpp`). It pins
  `stable-1.4436.0`, the last release whose MiniInstaller targets .NET
  Framework 4.5.2 and accepts Mono 5+; releases from `stable-1.4465.0`
  target .NET 7/8 and refuse Mono by design. The tab downloads `main.zip`,
  extracts it into the game folder, runs `MiniInstaller.exe` under the
  embedded Mono 6.8 (`trt_mono_run_tool`, no FNA backend), verifies the
  applied legacy layout (`orig\Celeste.exe` + `Celeste.Mod.mm.dll`), and
  asks for a Tiramisu restart because Mono is one-shot per process.
  Offline `tests/test_everest_install.cpp` (55 checks) wired into the gate.
- Everest download now parses GitHub's pretty-printed release JSON: the
  asset lookup matched the minified spelling only (`"browser_download_url":"`)
  and found nothing in the real API response, so the on-console tab could
  never resolve `main.zip`. It now skips whitespace around the colon.
- Everest install refuses the modern .NET layout (`Celeste.dll`, which the
  console host cannot boot) before downloading, and the dashboard labels it
  "Modern .NET Everest — not bootable" instead of reporting an install.
  Root `Everest.dll`/`everest.yaml` markers left by that rewrite no longer
  make the folder look bootable.
- Everest extraction is now console-safe: macOS/Linux natives (`.dylib`,
  `lib*.so*`) are skipped, and an existing `FNA.dll` / `FNA3D.dll` /
  `FAudio.dll` / `SDL2.dll` / `libtheorafile.dll` is kept. The host hands
  its D3D11 device to the FNA3D compiled into Tiramisu, so replacing those
  with the desktop bundle could break rendering/audio. The installer
  payload and loader are always refreshed from the pinned zip, so a stale
  payload from a different Everest release is never run.
- The CS:GO stage refusal now names CS2: `x86_steam` still blocks the
  32-bit Steam shape, and `csgo.exe` additionally explains that Steam
  DRM/VAC is not implemented and CS2 is the 64-bit Source 2 title to use.
- Named preflight blocker `x86_steam` (`TRT_PRE_X86_STEAM`): 32-bit title plus
  Steam files is refused with a plain-words reason instead of reporting
  "no known blocker" (CS:GO's shape). `launch_verdict.cpp` maps it to the
  shelf badge and `profile.json` blocker codes. `tools/game-stage.py` refuses
  the same shape before copying (unless `--force-32bit`), so a title that
  cannot launch is never staged and uploaded.

### Fixed
- Audit round (overflow/logic): game-stage refuses `--out` ancestors of
  the source (rmtree data-loss guard); PE header walks use wrap-safe
  bounds (mod manager, Vulkan push constants, Bink frame buffers, vk
  shadow copies, raw-input registration log); `strtol` clamps to guest
  32-bit long with ERANGE; x86 MOVZX/MOVSX register form extracts only
  the low byte/word. Each fix carries its own commit; executable tests
  cover game-stage (15/15) and the x86 interpreter.
- Audio slots: mixer slot reuse now follows XAudio2 FIFO completion
  (submit-sequence threshold from BuffersQueued) instead of freeing every
  slot whenever fewer than 8 buffers were queued; when all slots are
  genuinely in flight the tick is dropped rather than reusing a live
  buffer's storage.
- Overlay race: both composite paths recheck `g_ctx`/`g_swap` under
  `g_overlay_draw_mu` (the swapchain setter can null them between the
  unlocked fast-path check and lock acquisition).
- Mem flush bounds: FlushViewOfFile clamp is overflow-safe and
  flush_view_locked re-clamps against the view size (guest length near
  SIZE_MAX previously bypassed the clamp).
- D3D12 ExecuteIndirect: dedicated handler (was aliased to DrawInstanced
  with garbage counts) validates signature/argument buffer and replays
  DRAW_ARGUMENTS from mapped backing when present; command signatures
  now register in the live set. Draw logging is sampled like Dispatch.
- OpenAL threading: one mutex serializes guest API calls against the
  host pump (buffer PCM was freed/replaced under the submitting drain);
  `alSourceUnqueueBuffers` now returns the actual processed handles
  instead of zeros.
- FMOD Studio handles: validation now checks a live-object registry
  before dereferencing (stale guest handles previously crashed inside
  the check itself); `bank_free` purges decode-cache entries keyed by
  the bank pointer before freeing (system-level unload paths skipped
  the purge, aliasing future banks at the same address).
- Bink handles: shared ownership (registry holds a ref; open calls hand
  out refs) so `BinkClose` can never free an instance still in use.
- Vulkan sync honesty: `vkWaitSemaphores` compares timeline values
  (TIMEOUT when unreached, like fences); acquire tracks per-image
  acquired state (zero-timeout NOT_READY when all in flight), signals
  the acquire fence/semaphore, and present releases images with
  truthful per-swapchain results.
- D3D12 `SetEventOnMultipleFenceCompletion` implemented over the fence
  waiter machinery (ALL/ANY shared state, signals exactly once) instead
  of a fake S_OK that hung waiting guests forever.
- x86_exec arithmetic: DIV/IDIV quotient-overflow and divide-by-zero
  fault instead of truncating (incl. the INT64_MIN/-1 UB case); 8-bit
  DIV/IDIV split quotient/remainder into AL/AH with range faults; MUL/
  IMUL use AL as the operand and set CF/OF; 8-bit rotates mask counts by
  operand width, RCL/RCR rotate through carry, rotates no longer stamp
  SZP; group-1 ADC/SBB (0x81) implemented instead of silently no-oping.
- x86-32 interpreter flags: ADD carry-out now tests bit 31 of the
  carry-generate word (was whole-word and inverted), the full `jcc`
  condition table is implemented (JA/JG were conflated; JO/JNO/JBE/JS/JNS/
  JP/JNP were missing), PF is tracked for parity jumps, INC/DEC preserve
  CF and set OF on overflow, and TEST r/m32 (0x85) no longer routes
  through the 8-bit ALU path. Covered by 9 new hand-encoded tests in
  `tests/test_x86_32.cpp` (all fail against the previous interpreter).
- x86-32 interpreter 8-bit flags: byte-width CF/OF/SF/PF for the ALU
  group (SF was bit 31 of a zero-extended byte, CF/OF never set), and
  ADC/SBB now honor carry/borrow-in instead of plain ADD/SUB. Covered by
  7 new hand-encoded tests (6 fail against the previous interpreter; the
  PF case is a regression guard for the earlier parity fix).
- game-stage PE gate: optional-header magic must match the machine class
  (PE32 `0x10b` vs PE32+ `0x20b`); mismatched images are refused at
  staging instead of uploading an exe the host loader would reject.
  Covered by offline stage tests in both mismatch directions.
- OpenGL pixel formats: Choose/Describe/ChooseARB validate against the
  single advertised format (RGBA32/depth24/stencil8) and fail honestly
  (0 / no formats) for palette or oversize-depth/stencil/color requests
  instead of always returning format 1. Tokens verified against wglext.h.
- BinkGetRects: fills BINKRECTS (current frame number + full-frame rect
  from the parsed header, zero alpha rects) instead of leaving the
  caller's struct untouched.
- BinkGoto: frame 0 clamps to frame 1, preserving the 1-based FrameNum
  invariant (previously FrameNum could become 0).
- OpenGL honesty: `wglCopyContext` and `wglUseFontBitmapsA/W` no longer
  fake success; they return FALSE with a named log line so guests take a
  fallback path instead of using state/font lists that were never created.
- Celeste / FNA overlay stability: `src/host/swapchain.cpp` now actually
  enables `ID3D10Multithread::SetMultithreadProtected(TRUE)` on the shared
  D3D11 immediate context. It previously passed `FALSE` (the driver default)
  and then logged that protection was on, leaving the UI/guest/overlay
  context race in place.
- Everest downloads: the release lookup sent no `User-Agent`, which GitHub's
  REST API answers with 403. The request now identifies itself as
  `Tiramisu-Everest-Installer/1.0` before the first GET.
- Everest installs now reach the Mono preloader on a fresh install: the
  launch path only collected `mod_mgr_collect_mono_config` when a
  Tiramisu mod overlay was armed, so a freshly installed Everest (which
  lives in the game folder, not the mod store) was skipped. Collection is
  now gated on `armed_mods > 0 || mods enabled`, and the collector still
  returns early for the vanilla profile.
- A managed tool run now consumes the embedded Mono runtime explicitly:
  a second `trt_mono_run` in the same process fails with "restart
  Tiramisu" instead of re-initialising Mono after cleanup. A failed
  installer run keeps the restart offer too, since Mono is consumed from
  the moment `mono_jit_init` succeeds, so a retry needs a fresh process.
- Everest tab finds Celeste by its `Celeste.exe` as well as by its shelf
  name, so side-loaded or renamed copies are installable.
- Everest install detection now requires the patched `Celeste.exe` to
  differ from `orig\\Celeste.exe`. MiniInstaller's `Backup()` copies the
  exe before MonoMod runs, so a failed install left the same three files
  and was reported as a working Everest install (launching vanilla or
  half-patched Celeste).
- Everest install restores a missing `Celeste.exe` from `orig\\Celeste.exe`
  before downloading. MonoMod deletes and replaces the exe, so a crash in
  that window stranded the game with no exe and the installer refusing to
  start; an existing exe is never overwritten, and a folder with neither
  fails with a clear message instead of downloading a payload it cannot use.
- Everest install and game launch are now mutually exclusive: launching
  any game is blocked while the installer is working, and installing is
  refused while a guest is running. Mono is one-shot and the installer
  rewrites `Celeste.exe` in place, so overlapping the two could initialise
  the runtime twice or execute a half-patched image.
- Source 2 titles (CS2) no longer inherit Source 1's renderer and launch
  surface: `engine2.dll` / `cs2.exe` classify as Source 2, which stays on
  D3D11 instead of the D3D9 preference Source 1 gets, and it no longer
  receives the Source 1 `-game <mod>` switch or the GoldSrc `dsound` shim.
  CS2 has no D3D9 renderer, so the old choice selected a backend it never
  loads.
- Steam AppID detection now also reads `steam.inf` (`appID=`), so a normal
  Steam install - which has no `steam_appid.txt` - gets its real AppID
  instead of 0 (CS2/CS:GO: `game/csgo/steam.inf`). A bare
  `steam_appid.txt` still wins, and Spacewar's 480 placeholder no longer
  shadows a real `steam.inf`.
- CS2's client exe (`game/bin/win64/cs2.exe`) is pinned in executable
  scoring, so a shallow helper exe in the same install cannot be chosen as
  the main binary.
- CS2 console profile (extreme): a 60 fps cap target, a 50% render scale
  (~540p internal, compositor-upscaled) with the dynamic scaler free to
  drop to its 35% floor under load, lowest texture tier, and
  pad-to-keyboard input, keyed on AppID 730 (Steam still installs CS2 into
  the "Counter-Strike Global Offensive" folder). Source 2 also receives
  `-dx11`, so it stays on the D3D11 renderer the host provides instead of
  probing Vulkan first. A 30 fps lock remains available per game via
  `tiramisu.profile.ini` (`frame_rate_cap=30`, `resolution_scale=67`).
- Dynamic resolution scaler + detailed perf overlay: a rolling frame-time
  meter (average FPS and 1% low from the last 1024 presents) now drives an
  effective render scale that steps down fast under sustained load (floor
  35%, after a 3 s warm-up) and recovers slowly toward the user's
  `resolution_scale` with headroom. It applies at swapchain creation and
  whenever the guest (re)creates or resizes its swapchain
  (double-scaling on read-back sizes is guarded). Disable with
  `dynamic_resolution=0`. A per-game `present_mode=2` selects paced
  immediate presents at a 60 fps cap for on-console A/B testing against
  the default vsync present. The dashboard sysinfo pill and the
  in-game overlay header now also show CPU, GPU time, RAM used/limit, 1%
  low, and the effective resolution (with a `DYN` marker while scaled).
- FPS pass (host + bridges, from a full hot-path audit):
  - At a 30 fps cap with vsync on a ~60 Hz display, D3D11 presents now use
    `Present(2)` and skip the software pacer sleep, instead of sleeping to
    an unaligned anchor and then blocking in `Present(1)` (33 ms ± a vsync
    of judder).
  - The guest thread no longer sleeps 1 ms on every empty `PeekMessageW`
    (throttled `SwitchToThread`, max every 4 ms), and the host loop sleeps
    8 ms instead of 4 ms while a guest runs with no menu open.
  - The watchdog asks WinRT for memory/CPU times at 1 Hz instead of every
    10 ms tick, and log lines flush every 16 lines / 100 ms instead of per
    line.
  - Hot settings getters (frame cap, vsync, TFX switches, memory budget,
    deadzone, texture quality) are lock-free atomic mirrors, republished
    whenever live settings rebuild - no more settings mutex per draw,
    present, malloc or stick axis.
  - TFX creation tracking is gated on TFX actually being enabled (no
    mutex + hash insert per texture/view/state while it is off).
  - D3D11 state shadowing: redundant pipeline-state sets on the bridge
    proxies are skipped when identical to the value already applied this
    frame (shared per-real-context cache; generation expires every
    present and on `ClearState`/`ExecuteCommandList`/
    `SwapDeviceContextState`; class-instance sets never skip; the cache
    disables itself if the guest ever receives a real device/context
    pointer). Checked/skipped counts are exposed in render stats.
  - Vulkan fence semantics + draw state cache: fences have real
    reset/signaled state (signaled on submit completion, `VK_TIMEOUT`
    instead of always-success, timeline semaphore values recorded), and
    the vk draw replay no longer re-sets unchanged pipeline state per
    draw (cache cleared at renderpass begin/present).
  - D3D12 barrier validation: `ResourceBarrier` (and the GCL7 `Barrier`
    slot) now parse the byte-exact barrier structs instead of only
    counting them — null/non-live resources, unknown types, buffer
    subresource != 0, and non-COMMON no-op transitions fail visibly and
    are not applied; valid transitions update per-resource tracked state
    (seeded from creation InitialState).
  - D3D12 dispatch recording parity: `Dispatch` now records its group
    counts into the submission replay payload like draws do (sampled
    fail-visible log), and Reset/ClearState now clear the recorded
    draw/dispatch payloads (previously stale draws survived a reset and
    would replay on re-execution).
  - D3D12 clear recording parity: `ClearRenderTargetView` /
    `ClearDepthStencilView` record handle/color-or-flags/depth/stencil/
    rect count + first rect into the submission replay payload (sampled
    log), cleared on reset like draws/dispatches.
  - D3D12 bundle payload merge: `ExecuteBundle` appends the bundle's
    recorded draws/dispatches/clears into the parent list's replay stream
    (with counters) instead of only counting the call; a list executing
    itself as a bundle fails visibly.
  - D3D12 copy/resolve recording: buffer/texture/resource/tile copies and
    subresource resolves record into the submission replay payload
    (kind-tagged; texture regions keep dst xyz/types/subresources/box
    presence), merged on ExecuteBundle and cleared on reset.
  - D3D12 ResolveSubresourceRegion: the GCL1 slot is now a validated
    recording handler (full SDK arity; kind-5 payload with region
    geometry + format + resolve mode) instead of a stub-log.
  - D3D12 render-pass recording: GCL4 Begin/EndRenderPass record into the
    submission payload (RTV count + first target's handle/clear color,
    DSV handle/clear depth+stencil, flags); nested begins and unmatched
    ends fail visibly. Merged on ExecuteBundle, cleared on reset.
  - D3D12 GCL state setters: `OMSetFrontAndBackStencilRef`,
    `RSSetDepthBias`, and `IASetIndexBufferStripCutValue` now record into
    list state (with correct SDK arities) and snapshot into submissions
    like topology; bundle *state* is not merged into the parent (payload
    only), matching the existing ExecuteBundle scope.
  - D3D12 GCL setters round 2: `OMSetDepthBounds`, `SetViewInstanceMask`,
    and `RSSetShadingRate` record into list state with submission
    snapshots (correct arities; null shading combiners = pass-through).
  - D3D12 atomics + immediate writes: `AtomicCopyBufferUINT/64` (4-arg
    core signature, safe across SDK revisions) and
    `WriteBufferImmediate` (SDK-verified `{GPU VA, value}` params +
    optional modes) record into the submission payload as kinds 6–8.
  - D3D12 SetSamplePositions: validated recording handler (sample-count
    ∈ {1,2,4,8,16}, nonzero pixels, non-null positions, sanity cap);
    first 16 positions snapshot into submissions.
  - D3D12 RSSetShadingRateImage: validated recording setter (live-resource
    check; null disables, per SDK `_In_opt_`); resource snapshots into
    submissions.
  - OpenGL context attribs: `wglCreateContextAttribsARB` parses the
    requested version/profile instead of ignoring the list, fails visibly
    (NULL) for ES profiles, sub-3.1 core profiles, and invalid profile
    masks, and reports the requested profile via
    `GL_CONTEXT_PROFILE_MASK`.
  - Gap-trace records collapse per thread (64 repeats absorbed lock-free)
    instead of taking the global trace mutex on every QPC/tick/Peek;
    scheduler fast-wait diagnostics sample instead of running a .pdata
    search under the sync lock on every ready wait; the sampled SetEvent
    log now happens after the unlock; `ResumeThread` no longer sleeps
    500 ms per call.
  - Audio mixer: contiguous FIFO instead of per-sample deque push/pop, a
    one-frame decode cache, and a native-48 kHz fast path with no
    interpolation.
  - FMOD looping channels now stream in 250 ms chunks with per-channel
    offsets instead of re-pushing the whole sound (which also capped
    loops longer than ~4 s at their first 2 s through the mixer FIFO).
  - OpenAL pump is time-budgeted (~2 ms per call); OpenAL/Vulkan/MapView
    per-call logs are sampled; the Vulkan backend no longer flushes the
    D3D11 context per submit; FNA pad/mouse state and the Win32 keyboard
    state are read as single locked snapshots.
- FMOD bridge decode hardening (`src/trt/bridge_fmod.cpp`): the OGG
  decoder grew its buffer with 32-bit products that can wrap on a long
  stream (undersized allocation, heap overwrite) and never checked the
  first allocation. WAV chunk lengths could overflow the RIFF bounds
  check, and 64-bit-float WAVs were labelled 32-bit float even though the
  mixer only converts 4-byte floats, so they played as noise; they are
  now rejected into the named decoder-pending path.
- A managed tool run now keeps the Mono runtime initialised when Main
  returns (`trt_mono_config.keep_runtime`): the host restarts after an
  Everest install anyway, and tearing down MiniInstaller's large managed
  graph can fault after the patch is already on disk. The one-shot guard
  still refuses a second managed run in the same process.
- `console.py` now prints `ERROR: …` on connect failure instead of a traceback.
- `devportal.py` misleading 401 message corrected.

### Changed
- `docs/title-matrix.md`, `GAP-MAP.md`, `docs/04-support-roadmap.md`, `README.md`
  updated to reflect measured vs. unmeasured state.

## [0.2.2.171] — current shipped build

Baseline. See `git log` for prior history.