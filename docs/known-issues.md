# Tiramisu — known issues

Tracked limitations. Every entry here is a *measured* or *honestly unmeasured* fact,
not a guess. Rows are removed only when verified fixed on-device or in the gate.

## Console (on-device)

- **Xbox One / One S / One X: untested on hardware.** The profile path is now
  offline-gated (`tests/test_console_profile`, 69 checks): family table, 5120 MB Dev
  Mode budget, 32 MB ESRAM ledger on One/One S, and a per-family D3D11 level list that
  never asks a GCN 1.1 part for 11_1. None of that is on-device proof. Xbox One S/X are
  x86‑64, so
  PE32 and PE32+ guests are both in the PE space, and Dev Mode + Device Portal
  should install Tiramisu. Expected practical limits: One S is ~1.3 TFLOPS / 8 GB
  DDR3 and One X ~6 TFLOPS / 12 GB GDDR5; neither matches Series X|S headroom, so
  do not expect the Series‑S playables (RACCOIN, Celeste, God of War) or 60 FPS
  targets to reproduce. D3D12/Vulkan/Compute features and CPU‑bound titles are the
  first to fail. Treat the next step as an experiment until on-console proof exists.
  Full hardware/API mapping and the acceptance matrix:
  [docs/xbox-one-family.md](xbox-one-family.md).
- **Celeste v1.4.0.0 — audio silent (root cause fixed offline, pending on-device re-proof).**
  FSB5 Vorbis decode was disabled on console after it corrupted stack/heap memory
  (`AV in get_decoded`) on Series S. Root cause found and fixed: `stb_vorbis_info`
  was forward-declared as 20 bytes (missing `int max_frame_size` at +20) in
  `bridge_fmod_studio.cpp` and `bridge_fmod.cpp`, so `stb_vorbis_get_info()`
  overflowed 4 bytes (`0x400`/`0x800`) past the stack local via sret into adjacent
  pointers. Gate still defaults off (`fsb_decode = false`) until a hardware run
  confirms `fsb_decode=1` cleanly on-device. See `src/trt/bridge_fmod_studio.cpp`.
- **Factorio — untested on console.** Named target for 60 UPS + audio; not yet run.
  No `proof.json` exists for it.
- **CS:GO — cannot run on this runtime; now refused by name.** `csgo.exe`
  is PE32, 32-bit native compat is dead (`docs/03-evidence.md:81`), the x86
  JIT has no completed 32-bit title, and the synthesized Steam shim is the
  64-bit ABI while CS:GO also needs Steam DRM/VAC. Preflight now sets
  `TRT_PRE_X86_STEAM` for a native PE32 image with Steam files, the shelf
  badge says the title "is a 32-bit Steam title, which this console build
  can't run", and `profile.json` records `x86_steam`. Managed PE32 titles
  (Celeste's own shape) are exempt: they run under 64-bit Mono and resolve
  Steam P/Invokes against the host shim. Plain PE32 titles keep the
  experimental path. CS2 (64-bit Source 2) is the realistic alternative.
- **No per-run `proof.json` for legacy titles.** RACCOIN / Celeste / God of War
  evidence is flat legacy artifacts (`docs/proof/*.png/mp4/webp`), not the new
  structured `docs/proof/<name>/proof.json` format.

## Recently added (this session)
- **Celeste / FNA overlay stability (`src/host/swapchain.cpp`)** — the shared
  D3D11 immediate context was created with `SetMultithreadProtected(FALSE)`
  even though its own comment documented the overlay-over-Celeste deaths as
  the reason to serialize UI, guest and overlay submissions. It now enables
  driver-level protection (`TRUE`) and logs the real HRESULT on failure.
  Compile-verified on the MSVC/UWP host; console re-proof pending.
- **Everest installer tab (`src/host/everest_install.{h,cpp}`, `ui.{h,cpp}`,
  `main.cpp`, `src/trt/mono_host.{h,cpp}`)** — on-console Everest
  download *and install* for Celeste. Everest moved MiniInstaller to
  .NET 7/8 at `stable-1.4465.0`, and that installer refuses Mono
  ("MiniInstaller is unable to run under mono!"); the tab therefore pins
  `stable-1.4436.0` (net452), downloads its `main.zip`, extracts it, and
  runs `MiniInstaller.exe` under the embedded Mono 6.8 with the game
  folder as CWD. The legacy installer patches `Celeste.exe` in place and
  backs the original up to `orig\`; success is verified by that applied
  layout, not by the download alone. Mono is one-shot per process, so the
  tab asks for a Tiramisu restart (`CoreApplication::RequestRestartAsync`)
  before Celeste launches; a failed installer run keeps the offer because
  the runtime is consumed from `mono_jit_init` onward. A bare
  `MiniInstaller.exe` is no longer reported as "installed", and the modern
  .NET rewrite (`Celeste.dll`) is labelled not bootable and refused before
  download instead of being patched. The release-asset lookup accepts
  GitHub's pretty-printed JSON (a space after `"browser_download_url":`);
  the old minified-only match found no asset on the real API response, so
  the tab could never download anything. Install detection also requires
  the patched `Celeste.exe` to differ from `orig\\Celeste.exe`, because
  `Backup()` copies the exe before MonoMod runs and an aborted install
  otherwise looks identical to a finished one. A missing `Celeste.exe` is
  restored from that backup before the installer runs (never overwriting an
  existing exe), so a crash between MonoMod's delete and move can simply be
  retried. Extraction is console-safe: existing `FNA.dll` / `FNA3D.dll` /
  `FAudio.dll` / `SDL2.dll` / `libtheorafile.dll` are kept (the host's
  FNA3D handoff is built against the game's stack) and macOS/Linux natives
  are skipped, while the installer payload and loader are refreshed.
  Offline suite
  `tests/test_everest_install.cpp` (55 checks, in the gate) covers the
  pinned URL, real pretty-printed asset JSON, legacy payload extraction,
  applied/not-installed detection (including the copy-only state),
  modern-layout refusal, zip-slip refusal, wrapper unwrapping, console-safe
  extraction, version parsing, and mod-manager classification. On-console
  install/boot pending.
- **Named `x86_steam` verdict (`src/trt/engine_synthesizer.{h,cpp}`,
  `src/host/launch_verdict.cpp`)** — a PE32 title with Steam files is
  blocked by name instead of reporting "no known blocker", mapped to plain
  words on the shelf badge and to `profile.json` blocker codes. Regression
  coverage in `tests/test_engine_synthesizer.cpp` (PE32+Steam blocked with
  full caps; plain PE32 still runnable) and `tests/test_launch_verdict.cpp`.
- **x86 ABI conformance (`tests/abi-gaps.baseline` -> 0 gaps)** — pinned signatures across `cryptui`, `dhcpcsvc`, `directxmath`, `msvfw32`, `ncrypt`, `powrprof`, `shell32`, `xaudio2`, `xinput`, `comctl32`, and `criware`, plus corrected `steam_api` Breakpad/MiniDump arities (`x86_bridge.cpp`).
- **Universal Xbox Mod Manager (`src/host/mod_manager.{h,cpp}`, `mod_manager_vfs.cpp`, `webxfer.cpp`, `web_upload_page.h`, `ui.cpp`, `main.cpp`)** — vanilla-safe per-game mod storage with multi-mod stacking (`MAX_MOD_OVERLAYS=64`) across `Z:` and disc `D:`, `.shim-removed` tombstones, priority ordering + overlap conflict detection, named profiles (`default`/`vanilla`/custom), ZIP & chunked large-ZIP LAN upload, USB `.zip`/folder mod import, Unreal `~mods` auto-mapping, PE64/PE32 `.asi` + proxy `version.dll` loading, and Mono/Doorstop assembly preload hooks (`src/trt/mono_host.cpp`).
- **Media Foundation Audio & Steam Breakpad (`src/trt/bridge_mf.cpp`, `bridge_steam.cpp`)** — `IMFSourceReader` decodes audio buffers to PCM `IMFSample`s with real `MF_PD_DURATION` and seeking; `SteamAPI_SetTryCatchCallbacks` / `UseBreakpadCrashHandler` / `WriteMiniDump` store Breakpad state and invoke callbacks / dump logs.
- **TSan fixes (`bridge_fmod.cpp`, `bridge_gdi.cpp`, `bridge_user32.cpp`, `bridge_kernel32.cpp`)** — fixed FMOD `CreateSound` use-after-free, GDI/User32 `g_sel_mu`/`g_dc_mu` deadlock order inversion, and deferred fault scratch pre-reservation.
- **DirectStorage (dstorage.dll / dstoragecore.dll)** — real COM `IDStorageFactory` / `IDStorageFile` / `IDStorageQueue1` / `IDStorageStatusArray` async background I/O worker (`src/trt/bridge_dstorage.cpp`). The offline middleware gate verifies an asynchronous uncompressed file-to-memory read; unsupported destination types return `E_NOTIMPL`. Verify queue shutdown, cancellation, and a real game's streaming requests on Xbox before claiming coverage beyond the offline case.
- **Audio codecs & middleware (`src/trt/audio_codecs.cpp`, `bridge_fmod.cpp`, `bridge_fmod_studio.cpp`, `bridge_wwise.cpp`, `bridge_miles.cpp`)** — FMOD FADPCM (140-byte 4-bit ADPCM frames), WAV/FSB5/Wwise/Xbox IMA-ADPCM (`0x0002`/`0x0011`/`0x0069`), FSB5 PCM8/16/24/32/Float/MP3/FADPCM decode, Wwise `.bnk` (`BKHD`/`DIDX`/`DATA`/`HIRC` including `RanSeqCntr`/`SwitchCntr`/`ActorMixer` containers + RTPC/bus volume scaling + `.wem` PCM/ADPCM/embedded-Ogg Vorbis decode), and Miles Sound System per-handle WAV/MP3/Ogg PCM submission to the host mixer are now live and unit-tested.
- **Bink 2 video (`bink2w64.dll` / `binkw64.dll` / `bink2w32.dll` / `binkw32.dll`)** — built-in per-handle frame progression (`BinkDoFrame` / `BinkNextFrame` / `BinkGoto` + clean black buffer clear in `BinkCopyToBuffer`) prevents cutscene loops from soft-locking when native Bink DLLs are absent. Proprietary Bink video decode itself remains unavailable.
- **Turbo Resumable LAN Transfers & Direct Play-from-USB/SSD (`src/host/webxfer.cpp`, `webxfer_resumable.h`, `usb_volume_filter.h`)** — 4 MiB TCP window + HTTP/1.1 Keep-Alive + 6x parallel binary batching & striped 16 MiB chunk uploads with disk-persisted `.meta` resume across drops, plus zero-copy Direct Play-from-USB for readable root & `Games/` folders on external NTFS/exFAT SSDs and strict exclusion of Xbox internal `D:` (`DevelopmentFiles`).
- **Cuphead D3D11 `ResizeTarget(0, 0)` & sRGB blit fixes (`src/trt/bridge_d3d.cpp`, `src/host/swapchain.cpp`)** — `IDXGISwapChain::ResizeTarget` with zero dimensions no longer collapses the guest HWND to `0x0` (which caused Unity 5.6 to clamp to `320x240` with a `0x0` client rect), and `blit_texture_to_backbuffer` now preserves sRGB gamma via an sRGB RTV view on UNORM CoreWindow buffers. Pending on-console re-proof on Xbox Series S.
- **Oodle (oo2core_6_win64.dll)** — stubs return -1; games fall back to standard decompression.
- **Geo/locale (GetGeoInfoW, GetUserGeoID)** — honest stubs returning 0.
- **Managed (.NET) DLLs still cannot be initialised; the answer is now deterministic.** `src/trt/module_table.cpp` binds `mscoree!_CorDllMain` to a real BOOL-returning shim: FALSE for `DLL_PROCESS_ATTACH` (no CLR inside the guest, so the assembly's module initializer never runs), TRUE for detach/thread notifications, with the module named in the log. `_CorExeMain` posts a clean quit instead of returning into its IL stub. Both used to land on a `void` function, so the value the guest read was whatever the previous log call left in the return register — a managed DLL load "succeeded" or failed by accident across the 61 managed corpus images. A real CLR for managed *DLLs* is still absent; managed *exes* run under Mono (`trt_mono_run`).

## Desktop applications

- **Painting works; it is not a compositor.** Every DC now owns a real 32-bit
  raster surface (`src/trt/gdi_raster.cpp`) with an embedded 8x16 DejaVu-derived
  coverage font (`gdi_font8x16.h`, generated by `tools/gen_bitmap_font.py`):
  TextOut/ExtTextOut/DrawText, PatBlt, BitBlt, StretchBlt, SetDIBitsToDevice,
  StretchDIBits, Rectangle/Ellipse/Polygon/Polyline/LineTo, FillRect/FrameRect/
  InvertRect, SetPixel/GetPixel and clip rectangles all draw. Windows get the
  real paint cycle (WM_MOVE/SIZE/NCPAINT/ERASEBKGND/PAINT after show), one
  stable DC per window, and SaveDC/RestoreDC. Verified end-to-end by
  `tests/test_desktop_paint.cpp` (guest PE → WM_PAINT → pixels).
  Pixels are observed through BMP dumps (`TIRAMISU_GDI_DUMP=<dir>`); the console
  host still composites D3D, not GDI, so there is no on-screen GDI window yet.
- **Glyph coverage stops at Latin-1.** ASCII 32..126 plus Latin-1 160..255
  render (191 glyphs); U+0100 and above draw a hollow box (visible, never
  silent). The font is a bitmap scaled to the requested cell, so small sizes
  are legible but not hinted, and there is no anti-aliasing.
- **GDI paths, RoundRect, arcs, regions and transforms:** GDI paths record and
  replay (FillPath/StrokePath/SelectClipPath with a per-pixel clip mask),
  RoundRect corners are real ellipses, Arc/Pie/Chord rasterize, and the GDI+
  world transform is a full affine matrix. Still named: `WidenPath`,
  `SelectClipPath` modes other than RGN_AND/RGN_COPY, `PathToRegion` returning
  the bounding box, rotated bitmaps drawn as their transformed box, and glyph
  scaling under a transform (placement only).
- **Common dialogs do not open, but their text is now logged.** comdlg32 answers
  user-cancel (`FALSE` with the atom logged as `#id`) and DialogBoxParam* returns -1
  by name: there is no dialog host. `DialogBoxParamW`/`DialogBoxIndirectParamW` now
  parse the guest's DLGTEMPLATE (caption, size, style, every item id + text) and
  `MessageBoxIndirectW/A` read their `MSGBOXPARAMSW/A` text, so an engine's own fatal
  message ("Failed to initialize Direct3D") is in the log instead of discarded.
- **Printing is a named stub** (winspool.drv), and uxtheme/DWM answers classic-mode
  values (no theming, composition assumed on).

## Engine synthesizer

- **Launch preflight exists and names blockers.** `trt_engine_launch_preflight`
  (`src/trt/engine_synthesizer.cpp`) resolves the provisioned profile against real
  host capability before the first import binds: unreadable/ARM64 exe, missing engine
  payload, managed image without a Mono host, chosen API with no host device
  (`DXGI_ERROR_UNSUPPORTED`), D3D12 recorded-only, OpenGL traps, no compositor,
  anti-cheat, and graphics/audio imports that only bind to stubs. Verdict lines are
  logged (`trt: [PREFLIGHT] …`) and written into `.tiramisu/profile.json` under
  `"preflight"`. Covered by `tests/test_engine_synthesizer.cpp` stage 15, and
  measured on real titles by the corpus boot (`test_corpus_run --exe` prints a
  `PREFLIGHT <exe>` block before each boot): Cuphead and RACCOIN report only
  `no_gfx_device` + `no_compositor` in the headless harness; `gonext` reports
  `payload_missing` for `Go Next demo_Data`; openttd reports `gfx_not_executed`
  (OpenGL traps) + `no_compositor`. Only graphics/audio/middleware stubs are
  named — a game's own DLL (unityplayer.dll) is never called a stub.
- **Payload closure is checked, and an exe without its engine data is named.**
  Unity needs `<stem>_Data` plus `Managed`/`Mono` (Mono) or `il2cpp_data` +
  `GameAssembly.dll` (IL2CPP); UE needs a `.pak/.utoc/.ucas` or `Content`; XNA needs
  `Content`/`.xnb`. A missing piece is `payload_complete: false` +
  `missing_payload[]` in profile.json and a `payload_missing` preflight blocker.
  Measured on the corpus: Cuphead and RACCOIN close; `gonext` (Unity exe + DLLs with
  no `*_Data`) is now named instead of dying in "Failed to load mono".
- **A non-PE exe is refused, not assumed PE64.** The candidate list is walked in
  score order until one scans as a PE (so a launcher at #1 no longer hides the real
  binary), and `synthesizer: REFUSED <game> - not a readable PE (…); architecture is
  never guessed` is logged when none does.
- **Screen synthesis: 1280x720 windowed by default.** Unity gets
  `-screen-width/-screen-height/-screen-fullscreen 0`, Unreal gets
  `-windowed -ResX=1280 -ResY=720`, and Unreal also gets a synthesized
  `GameUserSettings.ini` under `<title>\Saved\Config\Windows[NoEditor]` (written
  into the guest's C: drive) so a shipped 4K/high-VRAM default does not spend the
  5 GB Dev-Mode budget on buffers the compositor cannot show. `TRT_SCREEN=WxH`
  overrides the size; profile.json records `"screen"`. Covered by
  `tests/test_engine_synthesizer.cpp` stage 16. Not yet synthesized: Unity
  PlayerPrefs (registry) screen keys, and engine .ini files other than Unreal's.
- **`TRT_SYNTH_DRY_RUN=1` classifies and preflights without writing.** The
  corpus boot harness sets it so running the synthesizer over `corpus-local/`
  never drops `steam_appid.txt`/`.tiramisu/` into a title's folder.
- **`steam_appid` 480 is recorded as synthesized.** profile.json carries
  `steam_appid_synthesized` (a preflight note) so a Spacewar sandbox appid is never
  mistaken for the title's real AppID.
- **Disc-image mounting: discovery now covers `.cue` and subfolders.**
  `trt_iso_find_image_in_dir` searches two levels down, prefers a cooked `.iso`, and
  resolves a `.cue` sheet to its `FILE` track; every candidate must open as an image
  (a truncated `.bin` is skipped, not mounted). A folder that ships both a stray
  installer and a disc image now mounts the image when the image's best exe wins.
  Covered by `tests/test_iso.cpp` stage 6.

## Engine walls (open)

- **ARM64 is the current guest-arch wall.** `game-stage.py` stages PE32 (x86-32)
  via the in-tree x86-32 JIT/interpreter (`tools/game_stage`/`src/host/main.cpp`)
  but refuses ARM64. PE32 is still experimental: no 32-bit title has a console
  completion artifact yet. ARM64 would need a separate interpreter/JIT and
  ABI decision (docs/console-type.md and docs/04-support-roadmap.md).
- **Xbox GDK / GameOS packages are not Windows targets.** An x64 Scarlett/GDK
  build (`MicrosoftGame.Config`, `gameos.xvd`, `xgameruntime`/`gamingservices`
  imports) is a console package, not a Win32 desktop game. The LAN dashboard and
  `tools/auto-compat.py` now flag it as unsupported instead of showing a
  misleading D3D11 badge. Tiramisu does not bypass platform or DRM checks.
- **D3D12 execution beyond the triangle gate.** Device/queue/list/PSO/draw/fence/present
  gate passes (`test_d3d12_triangle`); real game draw paths (descriptor tables,
  compute, barriers) and hardware execution remain unverified. The remaining
  `E_NOTIMPL` device surface is genuinely hard features (reserved resources,
  shared handles, pipeline libraries, protected sessions, lifetime trackers,
  meta commands, state objects, shader-cache sessions) — returning fake
  objects there would be worse than failing visibly, so they stay named.
  Barriers are validated on recording (byte-exact parse; null/non-live
  resources, unknown types, buffer subresource != 0, and non-COMMON no-op
  transitions fail visibly and are not applied) and each resource tracks
  its current state from creation InitialState through transitions.
- **Video decode** — unimplemented (Bink stubs added; real decode still missing).
- **VFS case sensitivity** — FIXED: `trt_vfs_resolve_case_insensitive()` walks path components case-insensitively as a fallback when exact path doesn't exist. Fast path (exact match) unchanged for performance.
- **Universal stub fallback** — NEW: unknown DLLs and missing symbols now auto-register as STUB (fail-visible, returns 0) instead of failing the import table. Games boot instead of crashing on missing exports. Calls are logged as STUB for visibility.
- **Real Bink video decode** — proprietary RAD Game Tools codec; built-in fallback skips cutscenes cleanly with frame progression (no soft-locks). Cutscene video frames remain unavailable without a game-shipped native DLL.
- **D3D12 game draw paths** — the triangle/presentation gate passes, but real game draw paths (descriptor tables, compute, barriers) remain untested.
- **Vulkan fence/submit semantics** — fences now have real state: reset clears, status reports signaled only after a submit with that fence completes, waits honor all/any and report `VK_TIMEOUT` instead of always succeeding (submits replay synchronously, so there is no pending GPU work to block on; timeline semaphore signal values from `vkQueueSubmit2` are recorded). The draw replay caches pipeline state per frame (invalidated at renderpass begin and present) instead of re-setting every state slot per draw. Remaining gaps: semaphore waits are synchronous-order only (no true GPU-timeline waits), and descriptor uploads still copy whole slices on first bind after a content change.
- **ARM64 / non-x86 guest archs** — not feasible today (same wall as game-stage; x86-32 JIT is in the tree and gated).
- **Wwise audio** — built-in `.bnk` (`BKHD`/`DIDX`/`DATA`/`HIRC` sounds & containers) + `.wem` PCM/ADPCM/embedded-Ogg Vorbis decode & RTPC volume are gated offline; custom stripped-header Wwise Vorbis codebooks and DSP effects still need native `AkSoundEngine.dll` or further codec work.
- **Crash reporting network POST** — setting toggle + local crash.log writing implemented. Network POST requires maintainer endpoint setup (see docs/crash-reporting-plan.md). Local payload shape is exercised offline via `tools/crash_report_preview.py`.
- **MinGW-compiled games** - low API coverage (e.g. botw-native 41.9%) due to GCC CRT function names not in bridge tables. The startup-critical names are now bound (`__main`, `_commit`, `_initialize_narrow_environment`, `_configure_narrow_argv`, `__get_errno`, `_set_invalid_parameter_handler`/`_invalid_parameter`); broader GCC CRT helper coverage remains.
- **Performance profiling** — no baseline measurements exist; needs real hardware.
- **Miles audio** — built-in `mss32.dll`/`miles.dll` decodes WAV/MP3/Ogg buffers and streams into the host mixer and reports completion cleanly (offline-gated); proprietary MSS compressed banks still prefer a game-shipped native DLL.
- **Kernel anti-cheat (EasyAntiCheat/BattlEye/Vanguard)** — unsupported by contract. Tiramisu does not bypass anti-cheat or DRM; a title that requires them is Tier X, not a work item.
- **Per-title quirks remain.** `tiramisu.profile.ini` is the supported override channel, but archive formats, launchers, save formats, and engine quirks can still require title-specific work. Generic provisioning removes bridge-registration boilerplate, not the need to validate a title.

## Host / tooling

- **VCLibs dependency path (Windows) unverified** in `console.py install`.
- **Sanitizer gate coverage** — `tools/sanitize-gate.sh` now builds and runs; 34
  suites are ASan/UBSan-clean on this tree. `test_libload`, `test_guest_eh` and
  `test_stage5` are skipped because their guest PEs are not built by the
  default gate, so those three paths are still only covered by the plain gate.
- **Four `test_d3d.cpp` fixtures** still use C99 array designators for the fake
  COM vtables (`-Wc99-designator`). They are vtable slot maps, not runtime
  behaviour, and are the only remaining warning in the test sources.
- **Crash reporting** — local crash bundles implemented and gated (`crash_report_write`, dashboard bundle export); network POST is plan-only until a maintainer endpoint is set up (see `docs/crash-reporting-plan.md`).

## Honesty contract

Nothing is removed from this list without a measured artifact or a gate pass. If a
wall moves, update `GAP-MAP.md` and this file in the same change.