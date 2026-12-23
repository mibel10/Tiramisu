#!/usr/bin/env bash
# tiramisu/tools/build-all-linux.sh
# One-shot Linux build: (optional setup) + gate + host + release.
# Usage:
#   TRT_JOBS=2 ./tools/build-all-linux.sh
#   TRT_JOBS=2 ./tools/build-all-linux.sh --setup
set -euo pipefail

here="$(cd "$(dirname "$0")/.." && pwd)"
cd "$here"

echo "== Tiramisu build-all =="
echo "repo: $(pwd)"
echo "branch: $(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo '?')"
echo "commit: $(git rev-parse --short HEAD 2>/dev/null || echo '?')"
echo "TRT_JOBS=${TRT_JOBS:-2}"
echo

if [[ "${1:-}" == "--setup" ]]; then
  echo "== setup-linux.sh =="
  bash ./tools/setup-linux.sh
  echo
fi

echo "== build-test.sh (gate) =="
TRT_JOBS="${TRT_JOBS:-2}" bash ./tools/build-test.sh
echo

echo "== build-host.sh =="
bash ./tools/build-host.sh
echo

echo "== release.sh =="
bash ./tools/release.sh
echo

echo "== DONE =="
