#!/usr/bin/env bash
# tiramisu/tools/build-msix.sh — one-command .msix build (host build + pack).
#
#   tools/build-msix.sh [out-dir] [--edge-spoof] [--skip-build] [--skip-gate]
#
# Default flow (Linux, per AGENTS.md / docs):
#   1. tools/build-host.sh  — offline gate (tools/build-test.sh), Mono UWP,
#      clang-cl UWP host link -> <out>/layout/tiramisu.exe
#   2. tools/pack.sh        — stage manifest/assets/guest exe, makemsix pack,
#      osslsigncode sign, verify (signature + round-trip unpack + identity)
#   3. summary              — artifact sizes + sha256 + deploy hint
#
# Variants:
#   --edge-spoof   KBM edition (Tiramisu-EdgeSpoof.msix, Edge identity)
#   --skip-build   reuse an existing <out>/layout/tiramisu.exe (pack only)
#   --skip-gate    export SKIP_GATE=1 for build-host.sh (loader test skipped;
#                  note tests/out/guest_hello.exe must already exist for pack)
#
# Per AGENTS.md: bump package/AppxManifest.xml Version BEFORE building.
# This script prints the manifest version and warns on a dirty tree; it
# never bumps the version itself.
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$here"

out="out"
edge_spoof=0
skip_build=0
skip_gate=0
for a in "$@"; do
  case "$a" in
    --edge-spoof) edge_spoof=1 ;;
    --skip-build) skip_build=1 ;;
    --skip-gate)  skip_gate=1 ;;
    -h|--help)    sed -n '2,21p' "$0"; exit 0 ;;
    -*)           echo "ERROR: unknown flag $a" >&2; exit 2 ;;
    *)            out="$a" ;;
  esac
done
[[ "$edge_spoof" == 1 ]] && export EDGE_SPOOF=1 || export EDGE_SPOOF=0

# ---- preflight ---------------------------------------------------------------
missing=0
for tool in makemsix osslsigncode openssl python3; do
  command -v "$tool" >/dev/null || { echo "ERROR: $tool not in PATH" >&2; missing=1; }
done
CB="${UWP_CROSSBUILD:-$here/../gow-uwp/ref/uwp-crossbuild}"
[[ -x "$CB/scripts/build.sh" ]] || CB="$HOME/gow-uwp/ref/uwp-crossbuild"
if [[ "$skip_build" == 0 && ! -x "$CB/scripts/build.sh" ]]; then
  echo "ERROR: uwp-crossbuild wrapper not found (set UWP_CROSSBUILD)" >&2
  missing=1
fi
[[ "$missing" == 0 ]] || { echo "FATAL: missing prerequisites (see above)" >&2; exit 2; }

version="$(sed -n 's/.*<Identity[^>]*Version="\([^"]*\)".*/\1/p' \
  package/AppxManifest.xml | head -1)"
echo "build-msix: manifest version ${version:-unknown} (identity: $([[ $edge_spoof == 1 ]] && echo EdgeSpoof || echo Xan.Tiramisu))"
if git rev-parse --is-inside-work-tree >/dev/null 2>&1 \
   && [[ -n "$(git status --porcelain 2>/dev/null)" ]]; then
  echo "WARNING: working tree is dirty; the package will contain uncommitted changes" >&2
fi

# ---- 1/3 host build ------------------------------------------------------------
if [[ "$skip_build" == 1 ]]; then
  echo "[1/3] host build: SKIPPED (--skip-build)"
else
  echo "[1/3] host build: tools/build-host.sh $out"
  if [[ "$skip_gate" == 1 ]]; then
    SKIP_GATE=1 "$here/tools/build-host.sh" "$out"
  else
    "$here/tools/build-host.sh" "$out"
  fi
fi
[[ -x "$out/layout/tiramisu.exe" ]] \
  || { echo "ERROR: $out/layout/tiramisu.exe missing after host build" >&2; exit 3; }
[[ -f "tests/out/guest_hello.exe" ]] \
  || { echo "ERROR: tests/out/guest_hello.exe missing (run the gate without --skip-gate)" >&2; exit 3; }

# ---- 2/3 pack + sign + verify --------------------------------------------------
echo "[2/3] pack: tools/pack.sh $out$( [[ $edge_spoof == 1 ]] && echo ' --edge-spoof')"
if [[ "$edge_spoof" == 1 ]]; then
  "$here/tools/pack.sh" "$out" --edge-spoof
else
  "$here/tools/pack.sh" "$out"
fi

# ---- 3/3 summary -----------------------------------------------------------------
echo "[3/3] artifacts:"
if [[ "$edge_spoof" == 1 ]]; then
  pkg="$out/Tiramisu-EdgeSpoof.msix"; cer="$out/edge-dev.cer"
else
  pkg="$out/Tiramisu.msix"; cer="$out/dev.cer"
fi
ls -l "$pkg" "$cer"
sha256sum "$pkg" "$cer" || true
echo
echo "Deploy:"
echo "  DP_HOST=<console-ip> DP_PASS=<portal-pass> $here/tools/deploy.sh install $pkg $cer"
