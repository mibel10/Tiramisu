# Celeste on Xbox — stability notes

Celeste v1.4.0.0 runs through the XNA/FNA path: `Celeste.exe` is managed
IL, Mono runs it, and FNA3D drives the host's D3D11 CoreWindow swapchain.
There is no guest PE32 execution involved.

## Crash causes fixed in this tree

### 1. XAudio2 read the wrong WAVEFORMATEX word (level-open crash)

`src/trt/bridge_audio.cpp` (`xe_CreateSourceVoice`) read bits-per-sample from
`w[5]`, the high half of `nAvgBytesPerSec`, instead of `w[7]`. Float voices
therefore reached the mixer as 16-bit PCM: full-scale noise plus reads past
the submitted buffer. This is the "loud noise, then the app crashes when a
level opens" report on the released build. The fix is on `master` and ships
in v0.2.46.0 and later.

### 2. FSB5 Vorbis stack overflow (audio-decode corruption)

`stb_vorbis_info` was forward-declared without `int max_frame_size`, so
`stb_vorbis_get_info()` wrote 4 bytes past the stack local in
`bridge_fmod_studio.cpp` / `bridge_fmod.cpp`. The struct now matches
stb_vorbis, and the FSB5 path has header/sample envelope checks plus
`bad_alloc` guards (`trt_fsb5_header_sane`, `trt_fsb5_sample_sane`).
`fsb_decode` still defaults off globally; the Celeste auto-profile opts in
because Celeste needs the decode for audible music.

### 3. Shared D3D11 immediate context was not thread-safe

`src/host/swapchain.cpp` shares one immediate context between:

- the launcher UI thread (`swapchain_render_frame` / overlay composite),
- the FNA guest thread (FNA3D presents and draws from its own thread),
- the main-loop fallback composite.

The code comment already named the symptom ("the overlay-over-Celeste
deaths") and said multithread protection serializes context calls, but the
call was:

```cpp
mt->SetMultithreadProtected(FALSE);  // actually off
log_line("graphics: D3D11 immediate context multithread-protected");
```

It now queries `ID3D10Multithread` on the device first (it is a device
interface; some drivers also expose it on the immediate context), then
calls `SetMultithreadProtected(TRUE)`, logs success only on `S_OK`, logs
the HRESULT on failure, and logs when neither object exposes the
interface. Querying only the context could silently skip the protection
when a driver implements it on the device alone. This is the fix for
crashes while the overlay is open and for driver-state corruption during
FNA presentation.

Note: `IDXGISwapChain::Present` itself is not covered by
`SetMultithreadProtected`. FNA3D presents from the guest thread and the
overlay path can present from the UI thread; a follow-up host-side swapchain
proxy or pause handshake is required to serialize `Present` as well. The
third-party `third_party/fna3d-src` tree explicitly forbids AI-authored
patches, so that change must be authored by a human or done entirely in
host code.

### 4. FMOD bridge decode and handle lifecycle

`src/trt/bridge_fmod.cpp` / `bridge_fmod_studio.cpp`, the FMOD path Celeste
actually uses for sound and music:

- OGG decode grew its buffer with 32-bit products: a long stream could wrap
  the sample count, producing an undersized allocation and a heap overwrite.
  The first allocation was also unchecked. It now uses 64-bit math, bounded
  growth, and checked allocations.
- WAV chunk lengths could overflow the RIFF bounds check (`pos + clen` as
  u32), and 64-bit-float WAVs were labelled 32-bit float even though the
  mixer's reader only converts 4-byte floats - they played as noise. f64 is
  now rejected into the named decoder-pending path.
- The handle table never recycled slots. Every `PlaySound` allocates a
  channel and the guest API has no channel release, so a long session went
  permanently silent after 1024 plays. Channels are now reclaimed only when
  nothing can still reach them (real FMOD recycles from a fixed pool).
- `Sound_Release` freed the PCM while a channel could still be feeding from
  it (use-after-free on the feeder thread). Referencing channels are now
  stopped and unregistered before the buffer is freed.
- The looping-channel registry cap was raised from 32 to 64, and the Studio
  PCM cache is now purged when a bank is unloaded (it is keyed by the bank
  pointer, so a later bank at the same address could receive stale PCM).

## Verification performed

- `main.cpp`, `ui.cpp`, `swapchain.cpp`, `everest_install.cpp`,
  `mod_manager.cpp` and `mod_manager_vfs.cpp` compile with MSVC 19.51
  (VS 18 Community), Windows SDK 10.0.26100, `/std:c++20`, x64, with
  `WINAPI_FAMILY=WINAPI_FAMILY_APP` / `TIRAMISU_UWP_HOST`. Exit code 0 for
  all; only pre-existing float-conversion warnings remain.
- The portable Everest installer test is 55/55 green
  (`tests/test_everest_install.cpp`), including the real pretty-printed
  GitHub release JSON, the modern-layout refusal, and console-safe
  extraction (runtime DLLs kept, macOS/Linux natives skipped).
- `bridge_fmod.cpp` and `bridge_fmod_studio.cpp` compile with the same
  MSVC/UWP flags, and the FSB5 envelope suite (`tests/test_fsb5_sanity.cpp`,
  15 checks) runs green on the Windows harness against the real code.
- Looping FMOD channels stream in 250 ms chunks with per-channel offsets
  (`feeder_submit_chunk`): the old whole-sound re-push re-converted the
  first ~2 s through the mixer FIFO cap every step, so loops longer than
  ~4 s never progressed past their first 2 s.
- The settings suites run green locally (`tests/test_settings.cpp` 83/83,
  `tests/test_settings_linkage.cpp` 39/39) against the lock-free settings
  mirrors, and the touched bridge TUs (D3D11, kernel32, thread, user32,
  input, FNA platform, Vulkan, mem) syntax-check clean.
- The pre-launch verdict suite is 41/41 (`tests/test_launch_verdict.cpp`),
  including the new `x86_steam` hard-refusal helper (native PE32 refused,
  managed PE32 exempt).
- Full link and on-console boot still need the official Linux/CI gate
  (`tools/build-test.sh` + `tools/build-host.sh`, which build the UWP Mono
  static library and FNA/FAudio) and a Dev Mode console.

## Xbox One family caveat

`docs/known-issues.md` records that Xbox One / One S / One X are not
on-device tested. They are x86-64 and install the same package, but the
Series-S playables were never re-proven on the weaker GCN 1.1 / DDR3
hardware. If Celeste still crashes on a One S after this build, the next
evidence needed is the console log:

1. Device Portal -> File Explorer -> LocalAppData -> Tiramisu.
2. Copy `LocalState\tiramisu.log` and any `LocalState\crash` bundle.
3. Include the exact place it crashes (title screen, Chapter 1, overlay
   open, audio start).

That log names the failing bridge/module; without it, further changes are
guesses.

## CS:GO

CS:GO (`csgo.exe`) is 32-bit PE32 and needs Steam DRM/VAC. The console's
32-bit native compatibility path is dead (`docs/03-evidence.md:81`), and the
in-tree x86-32 JIT has no completed 32-bit title. This is a platform wall,
not a Celeste-style bridge bug. CS2 is 64-bit Source 2 and is the realistic
candidate on this runtime.

The launcher now refuses this shape by name instead of reporting "no known
blocker": a native PE32 image with Steam files (`steam_api.dll` /
`steam_api64.dll` / `steamclient64.dll`) sets `TRT_PRE_X86_STEAM`, the shelf
badge says the title "is a 32-bit Steam title, which this console build
can't run", and `.tiramisu/profile.json` records the `x86_steam` code.
Managed PE32 titles are exempt (they run under 64-bit Mono against the host
Steam shim — Celeste's own shape). Plain PE32 titles keep the experimental
x86 path and only carry the advisory note.

## CS2 extreme profile and present A/B

The CS2 preset (AppID 730) targets 60 fps: cap 60, `resolution_scale=50`,
texture tier 0, dynamic scaler on (35% floor). D3D11 pipeline state sets go
through a shared per-real-context shadow cache (`bridge_d3d.cpp`): a set
identical to the one already applied this generation is skipped (no TLS
switch, no driver call). The cache is keyed by the *real* context because
`wrap_real_d3d11_context` mints a fresh proxy per call; it expires every
guest present and on `ClearState`/`ExecuteCommandList`/
`SwapDeviceContextState`; class-instance shader sets are never skipped; and
it disables itself permanently if the guest ever obtains a real
device/context pointer (swapchain `GetDevice`, QI fallback), which would
otherwise bypass the proxies. Checked/skipped counts are in the render
stats (`d3d11_shadow_checked/skipped/disabled`).

`present_mode=2` in a per-game `tiramisu.profile.ini` selects paced
immediate presents at cap 60 (software pace to the 16.7 ms anchor, then
`Present(0)`) instead of the default vsync `Present(1)`. On-console A/B:
run the same 10-minute bot/deathmatch segment with `present_mode=0` (or
unset) and with `present_mode=2`, and compare the overlay's 1% low and p95
frame time; keep whichever wins for that title.
