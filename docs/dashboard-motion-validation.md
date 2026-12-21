# Dashboard motion on Xbox

Open **Settings → Appearance → Animations**. Moving through Backgrounds changes
the live draft. The five tiles below the Home preview use the same D3D11 shaders
as the dashboard. Interactions, Motion, Advanced, and Presets edit the same draft.
Apply persists it. Cancel discards it. Saving a preset writes its own slot.

An initial install uses the Champagne theme with animated Waves. Existing
theme and background selections keep their stored values. The animation
modules preserve the Home feature, library and storage widgets,
Continue Playing cards, and the five dashboard tabs. The host suspends motion
resources while a guest owns the swapchain. A system or dashboard reduced-motion
preference freezes procedural motion and settles dashboard transitions.
Use **Play startup animation** in Settings to show the optional startup video.
Reduced motion also skips the video.

## Xbox One family frame budget

| Console | Classic shader target | Focused shader refresh ceiling |
| --- | --- | --- |
| Xbox One and One S | Up to 640 × 360 | 30 Hz |
| Xbox One X | Up to 960 × 540 | 30 Hz |

The launcher scales the procedural texture to the existing swapchain and draws
Direct2D text, artwork, and controls at the launcher resolution. Custom
backgrounds use their quality level within the same size budget. The dashboard
present loop can display and accept input between shader updates. Unfocused
motion uses up to 5 shader refreshes per second. Static backgrounds on the One
family reuse the rendered texture until its settings or size change.

At a 1920 × 1080 launcher size, one shader update at the profile limit covers one ninth as
many pixels on One and One S and one quarter as many on One X. These ratios
count shader pixels before the upscaling pass. Steam's opaque page skips the
procedural pass. The game shelf and USB lists rebuild when their source changes.
Progress continues to update every 100 ms, and mod status reads wait for the
Library selection to settle. Starting a game releases dashboard render
textures while retaining the compiled dashboard shaders for the return to Home.

The offline motion suite passed 17,306 runs in a 60-second soak. It covers the
size limits, 59.94 Hz input cadence, missed frames, palette invalidation and
focus changes. The Windows SDK compiled the classic vertex, classic pixel and
composite shaders at Shader Model 5. The patched UWP host built and passed its
subsystem and export checks.

The console validation gate is a before-and-after run with the same content,
display mode, console model and dashboard settings. Record frame intervals in
an idle Home session, while scrolling the library, and during repeated tab
switches. Include a large library, a USB install in progress, and a return
from gameplay. Repeat on Xbox One, One S and One X. Offline shader and cadence
checks do not establish on-console frame rates.

## Dashboard presentation and Steam under load

With VSync on, DXGI paces the dashboard. With VSync off and a frame cap
configured, the launcher waits for a monotonic frame deadline without spinning
the CPU. If a frame misses a whole interval, the scheduler starts a fresh
interval instead of submitting a backlog. The FPS overlay counts successful
host presents and resets its measurement when a game takes over.

Enable **Show system specs overlay** to record a one-second dashboard sample about
every ten seconds in `tiramisu.log`. The sample includes present calls per
second, the approximate 95th percentile and worst interval in milliseconds,
and the number of intervals above 50 ms. These are host timings. Capture
hardware output separately when measuring display pacing or latency.

The shelf presenter reads mod metadata on a single background worker. It drops
a completed badge when the user has changed selection. Steam uses its own
presenter and keeps its last snapshot when a worker holds the account lock.
Steam rows are rebuilt when the library or download queue changes. Tools
refreshes the log tail four times per second and shows the newest 60 lines.
The same log serialization preserves recent lines in local crash reports.

For each Xbox model, measure the same five-minute idle and navigation workloads
on the original and patched builds. Include Home, Library, Steam and Tools,
with a signed-in owned-game download and a cancel/retry in the Steam pass.
Check that controller and mouse navigation remain responsive, verify that a
game opens and returns to the shelf, and record the profile, display mode,
VSync and frame cap used. Compare worst and 95th-percentile host intervals as
well as average frame rates.

The offline dashboard suite passed 77,437 runs in a five-minute soak. The
console profile suite passed 93 checks covering all five retail models,
and the telemetry regression fixture passed 174 checks. This verifies the
scheduler, profile selection, and bounded log tail in the test harness.

### Series S stability preview

The signed `0.2.30.0` preview built from `9a4688e` ran with its own app storage
on a retail Series S in Dev Mode. The host selected the `series_s` profile,
reported its 5,120 MB app budget, and created a 1920 × 1080 swapchain. VSync
was enabled. The run included paired LAN keyboard navigation across dashboard
tabs and a live Steam Store search while signed out.

The harness ran for 300 seconds and sent 15 Tab inputs. The preview recorded
25 one-second sample windows through its 240-second heartbeat, then logged a
UWP suspension. Across all 25 windows, successful presents ranged from 59.6
to 60.0 per second, with a median of 59.9. The highest window p95 was 22 ms.
The initial window recorded a 65 ms interval, the only sampled interval over
50 ms. In the 18 windows collected by the navigation harness after startup,
the maximum p95 and worst interval were both 18 ms. The console returned to
the previously installed standard app after the run.

These samples measure host presentation. A matched baseline, a longer
uninterrupted run, gameplay and signed-in downloads are pending. The physical
Xbox One, One S, One X and Series X runs still require access to those consoles.

## Series S verification

The 0.0.5.0 Motion Preview MSIX was built and signed from the resumed source,
then installed as the existing private preview package. The package includes
development-only D3D11 timestamp queries and an offscreen Direct2D comparison
test. The standard host excludes both with the build flags left unset.

- The hardware render test drew all 20 interactions with their flag off and on.
  All 20 returned `S_OK` and produced distinct pixels. Physics scrolling drew
  664,115 changed pixels with a six-row test shelf. The earlier twelve-item
  fixture filled the three visible rows and never requested a scroll.
- All 20 shader backgrounds changed pixels outside the preview tiles. Median
  measured background passes ranged from about 0.04 to 0.19 ms at the preview's
  stock settings. The samples cover the shader pass, including particles where
  applicable.
- The reduced-motion test sampled a stationary region on the dashboard and
  found zero changed pixels. The active configuration survived a cold restart,
  and the next session omitted the startup animation. Cancel preserved the
  previously applied configuration.
- The normal Home Play control launched the packaged PE fixture. Runtime logs
  recorded its `0x1DEA` marker and `rc=OK`, followed by a return to the shelf.
  These are launch-path checks using a small fixture.
- Keyboard and pointer navigation were exercised through the existing LAN input
  path. The render fixture exercised controller focus rendering. Physical input
  devices and a retail game session remain outside these measurements.

The Linux test gate includes `tests/test_dashboard_motion.cpp`. The standalone
test uses the standard C++ compiler.

```sh
c++ -std=c++20 -O2 tests/test_dashboard_motion.cpp -o /tmp/test-dashboard-motion
/tmp/test-dashboard-motion
```

To reproduce the console checks, build a private package with
`TRT_DASHBOARD_MOTION_BENCH` and `TRT_DASHBOARD_MOTION_VISUAL_TEST` in the host
compiler defines. Supply the bundled PE fixture and at least one library entry.
Read `motion-gpu.csv` and `motion-interactions.csv` from the preview package's
LocalState. The timestamps measure background rendering and its particle pass.
The offscreen interaction timings also include pixel readback.

## Existing library deployment

The 0.2.9.3 local update uses the Xbox package identity already assigned to the
keyboard and mouse build. It retains the 13 game folders and the recovered
appearance presets. The library lists 12 entries. The BAPBAP folder contains game
data and needs its executable before it can appear in the shelf.

Real cover art exposed a Direct2D failure in the animation preview. Perspective
cover draws now use linear interpolation, and the dashboard logs the first
failure if Direct2D rejects a frame. The Series S check used the actual library
and confirmed both the covers and the editor controls render together.

## Graphite dashboard and companion

Graphite uses matte surfaces and a focused accent. The native Xbox dashboard shares those surface and focus treatments across its existing pages. Existing animation presets and console frame-budget controls remain available under Appearance. Steam uses its own blue accent on a matte canvas. The Series S preview rendered the dashboard and returned to Home after the two December 6 runtime probes.

The browser design preview uses a sample library. Its keyboard launch, modal focus return, tab navigation, motion setting and mobile layout passed the rendered-browser checks. Impeccable reported zero findings on the rendered Home preview. The embedded LAN companion passed its mobile layout and pairing flow with fixture endpoints. Agent tests passed 22 checks. Two Tk desktop checks requiring a display were skipped.

## Startup recovery and the top-right logo

On Series S, public build `0.2.33.0` stopped at the startup background before
the dashboard appeared. Device Portal and the LAN server still responded, and
there was no running guest. An app restart restored the normal shelf and the
existing library. The captured log ends after the first dashboard heartbeat
and leaves the exact stalled call undetermined.

Tiramisu now opens to Home by default. If startup video is enabled, the
renderer uploads decoded frames before the Direct2D draw batch, reuses the
video bitmap, and shows Home if the upload fails. The original Tiramisu logo
has its own cached bitmap in the top-right status button. The settings
round-trip and browser logo interaction passed, and the UWP host linked.

## Top-right dashboard status

The status bar keeps the Home grid's right-column dimensions. Its middle shows
measured dashboard presents per second and the active input type. Steam
download progress still takes priority while a transfer is active. The clock,
Wi-Fi shortcut and original logo retain their positions in the bar.

Controller battery reads run on a background worker. When the active gamepad
reports capacity, the bar shows a percentage. It uses the platform's charging
state for the lightning glyph. A wired XInput report shows USB. With only the
XInput battery level available, the bar shows the reported level. The Series S
preview displayed 60 FPS and KB+M. The offline dashboard suite checks input
selection and battery percentage conversion.

## Native drawing workload

The dashboard reuses up to 512 single-line DirectWrite layouts. The cache
includes the text, font, bounds, and alignment, so changes to labels and
resizing produce fresh layouts. A changing log cannot grow the cache
indefinitely. The Wi-Fi outline and common gradients also use retained
resources. A page entrance drops its opacity layer as soon as it is fully
opaque, while its position and scale continue to animate.

Procedural background bytecode compiles on a worker. The dashboard draws
against a solid background until compilation finishes, then creates the
Direct3D resources on the render thread. A compilation failure falls back
to the classic background and records the failure in the log.

Xbox One, One S and One X use linear filtering for cover art. With adaptive
quality enabled, their Blur Reveal uses the existing page fade and translation
without the full-page Gaussian blur. Turning off adaptive quality restores
the blur on those models. These settings apply to the dashboard renderer.

The offline dashboard regression suite passed 48,662 runs in 180 seconds,
and the console profile suite passed all 93 checks.

### Series S measurements

The signed private packages used the same 1920 × 1080 swapchain, VSync,
appearance settings and 13 fixture entries. The 111-second baseline used
paired Tab input. The 115-second updated run used paired pointer clicks and
verified the selected tab in each capture. An earlier updated run stayed on
Steam during the keyboard script despite receiving Tab events. The pointer
run covered all five dashboard pages and returned to Home after launching
the PE fixture.

| Sampled host metric | 0.2.35.0 baseline | Updated |
| --- | ---: | ---: |
| Median presents per second | 59.9 | 59.9 |
| Worst startup interval | 500.8 ms | 213.7 ms |
| Startup window p95 | 60 ms | 51 ms |
| Startup intervals above 50 ms | 2 | 3 |
| Worst sampled interval after startup | 23.7 ms | 18.2 ms |
| Post-startup intervals above 50 ms | 0 | 0 |

The launcher sampled one-second windows about every ten seconds. The
remaining cold-start hitch and events between those windows need further
measurement. The updated package rendered with the One, One S, One X and
Series X profile overrides on the Series S. Each model still needs its own
hardware run with real cover art, an active transfer and a return from a game.

The first standard-package update stalled during the Home dissolve with
the real 11-game library. The default direct-to-Home path now starts with
settled entrance clocks. The optional startup video still drives its
transition, and changing tabs still starts a page transition. With the
library and saved motion profile intact, the standard `0.2.35.3` build
showed Home in 2.8 seconds after installation and in 2.5 to 2.9 seconds
across three cold restarts.

Dashboard tab shortcuts now track keyboard Tab and controller shoulders
independently and read the paired keyboard directly. The signed `0.2.35.4`
preview advanced from Steam to Tools with Tab and completed the full five-page
cycle using the same paired keyboard script. The regular package showed Home
in 2.7 seconds after installation and in 2.6 to 2.8 seconds on three cold
restarts. Its first keyboard check stayed on Steam at the sampling point,
then the repeated check visited all five pages and returned to Home.

### Series S freeze follow-up

The `0.2.36.0` console capture showed the Home pixel dissolve stopped
partway over the real library. Device Portal responded while the app's LAN
status endpoint did not. The dashboard came back when `0.2.37.0` launched.

The dissolve now draws from one 45 KiB texture instead of issuing up to
576 individual rectangle fills per frame. The 20 masks retain the original
tile order. When the CoreWindow is hidden, the launcher releases motion
targets and pauses presentation while continuing to service events and LAN
controls. DXGI present failures log their result and back off between retries.

The signed `0.2.37.1` standard package reopened the 11-game library on its
first launch and on two cold restarts. It returned to Home from Dev Home
twice, with both pause and resume recorded. Twenty pointer-driven page
changes and a full keyboard tab cycle completed with no dashboard draw or
present errors. The saved motion profile and game directory inventory
matched before and after installation. The offline motion suite completed
20,674 runs in 75 seconds, including the pixel masks and their timing.
The startup crash file matched the preexisting copy, and the runtime
self-test returned OK. The console continued using polled mouse readings
after GameInput declined the callback. Its configured network game directory
was still inaccessible.
