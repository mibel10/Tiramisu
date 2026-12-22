#!/usr/bin/env bash
# tiramisu/tools/setup-linux.sh — best-effort Linux builder setup for this fork.
#
#   bash tools/setup-linux.sh            # check only
#   bash tools/setup-linux.sh --install  # apt install what is missing (needs sudo)
#
# Target: Debian/Ubuntu. The upstream gate (tools/build-test.sh) needs
# clang-19 + lld-link + python3; the UWP host build additionally needs xwin,
# makemsix, osslsigncode and the external uwp-crossbuild wrapper.
set -uo pipefail

INSTALL=0
[[ "${1:-}" == "--install" ]] && INSTALL=1

have() { command -v "$1" >/dev/null 2>&1; }
ok()   { printf '  [ok]   %s\n' "$*"; }
miss() { printf '  [MISS] %s\n' "$*"; }

echo "== 1. Distro packages =="
PKGS=(build-essential git curl unzip zip python3 python3-pip pkg-config
      clang-19 lld-19 llvm-19 osslsigncode
      mesa-vulkan-drivers libgl1 libegl1)
if have apt-get; then
  if [[ $INSTALL == 1 ]]; then
    sudo apt-get update
    sudo apt-get install -y "${PKGS[@]}"
  else
    for p in "${PKGS[@]}"; do
      dpkg -s "$p" >/dev/null 2>&1 && ok "pkg $p" || miss "pkg $p (run with --install)"
    done
  fi
else
  echo "  apt-get not found — install the equivalents manually: ${PKGS[*]}"
fi

echo "== 2. Compiler / linker =="
have clang-19 && ok "clang-19 ($(clang-19 --version | head -1))" || miss "clang-19"
have clang++-19 && ok "clang++-19" || miss "clang++-19"
have lld-link && ok "lld-link" || miss "lld-link"
have python3 && ok "python3 ($(python3 --version))" || miss "python3"

echo "== 3. Windows SDK headers (xwin) =="
XWIN_DIR="$HOME/.cache/uwp-crossbuild/xwin"
if [[ -d "$XWIN_DIR/sdk" ]]; then
  ok "SDK at $XWIN_DIR"
else
  miss "SDK at $XWIN_DIR — run:"
  echo "         xwin --accept-license --arch x86_64 splat --output $XWIN_DIR"
  echo "         (install xwin first: pip install xwin, or use the copy from the uwp-crossbuild wrapper)"
fi

echo "== 4. Packaging / signing =="
have makemsix && ok "makemsix" || miss "makemsix (dotnet tool install --global MakeMsix, or the uwp-crossbuild copy)"
have osslsigncode && ok "osslsigncode" || miss "osslsigncode"

echo "== 5. uwp-crossbuild wrapper (external, not in this repo) =="
CB="${UWP_CROSSBUILD:-$HOME/gow-uwp/ref/uwp-crossbuild}"
if [[ -x "$CB/scripts/build.sh" ]]; then
  ok "wrapper at $CB"
else
  miss "wrapper at $CB (set UWP_CROSSBUILD to your checkout)"
fi

echo "== 6. Memory advice for a 4 GB laptop =="
SWAP=$(swapon --show --noheadings 2>/dev/null | wc -l)
if [[ "$SWAP" -gt 0 ]]; then
  ok "swap active: $(free -h 2>/dev/null | awk '/Swap:/{print $2}')"
else
  miss "no swap — create 8 GB before building:"
  echo "         sudo fallocate -l 8G /swapfile && sudo chmod 600 /swapfile"
  echo "         sudo mkswap /swapfile && sudo swapon /swapfile"
fi

echo
echo "Next steps (after the [MISS] items are resolved):"
echo "  git clone <your-fork> tiramisu && cd tiramisu"
echo "  TRT_JOBS=2 tools/build-test.sh     # official offline gate"
echo "  tools/build-host.sh                # UWP host"
echo "  tools/release.sh                   # signed msix"
