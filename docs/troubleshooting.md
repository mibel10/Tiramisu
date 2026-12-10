# Tiramisu — troubleshooting

## Staging / deploy

- **"32-bit exe refused"** — Tiramisu runs PE32+ only. There is no 32-bit path yet.
- **Install fails with 401** — check credentials in `~/.hermes/.env` / dashboard login
  (`admin` / `terminus` by default). `devportal.py` prints the portal's response.
- **Connect error prints `ERROR: …`** — the portal is unreachable or TLS failed.
  Confirm `XBOX_IP`/portal URL and that the device is in Dev Mode.
- **Install says "successfully installed" but the app shows 0 MB and never launches** — Dev Mode package registration can get stuck on a stale entry from a previous failed install, so the new deployment silently skips unpacking the payload and leaves a 0 MB shell. Fix: fully remove the package first, then install fresh. In Device Portal, uninstall Tiramisu (back up saves first — removing the package wipes LocalState; use Saves & Support → Backup Saves), then install the `.msix` again. From a PC command line, `WinAppDeployCmd uninstall` the package, then install. Do not install the same version twice over itself (same-version reinstall is refused). Never run pasted PowerShell one-liners from strangers that download and execute remote scripts — that is not a fix, it is remote code execution.
- **Missing game directory after stage** — `game-stage.py` records `staging.json`;
  re-run with `--set key=value` to write `tiramisu.profile.ini`.

## Runtime

- **Celeste audio is loud noise / crashes when a level opens** — fixed in
  master (ships in the next release): the XAudio2 bridge read
  bits-per-sample from the wrong WAVEFORMATEX word, so float voices reached
  the mixer as 16-bit — full-scale noise, reading past the submitted buffer.
  If audio is still wrong on the next release, file an issue with the console
  log.
- **Celeste crashes during gameplay or when the overlay opens** — fixed in
  this fork: `swapchain.cpp` shares one D3D11 immediate context between the
  launcher UI thread, the FNA guest thread and the overlay composite, but
  called `SetMultithreadProtected(FALSE)` and then logged that protection was
  active. It now enables driver-level serialization (`TRUE`) and logs a real
  failure instead of claiming success. Compile-verified with the MSVC/UWP
  host; console re-proof is still pending. If it still crashes, send
  `LocalState\tiramisu.log` (see `docs/celeste-stability.md`).
- **Everest install fails or Celeste stops booting after it** — check
  `miniinstaller-log.txt` in Celeste's folder. A missing `Celeste.exe` is
  restored from `orig\Celeste.exe` automatically on the next attempt; for
  any other failure copy `orig\Celeste.exe` back over `Celeste.exe`, delete
  a `Celeste.dll` left by a modern .NET attempt, and restart Tiramisu (Mono
  is one-shot). See `docs/everest-xbox-fork.md`.
- **Crash on launch** — check the local log (always written). Named refusal
  messages in the log point at the failing bridge; file an issue with the log
  excerpt (no PII).
- **D3D12 title fails to render** — only the triangle gate is proven; real
  draw paths may be unimplemented. See `docs/known-issues.md`.

## Build / dev

- **`build-test.sh` fails at §34 (settings)** — `settings.cpp` must not reference
  the engine; push FSB-decode state from `main.cpp` instead.
- **Stale `tests/out/libtrt.a`** — the gate starts with `rm -rf trt_objs libtrt.a`;
  a killed run leaves it missing. Re-run the gate.
- **`TRT_JOBS>=3` OOMs** — use `TRT_JOBS=2`.
- **Matrix out of date** — run `tools/title-matrix.py --check`; regenerate with
  `tools/title-matrix.py` after adding a row to `docs/proof/titles.json`.