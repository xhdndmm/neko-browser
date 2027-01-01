#!/usr/bin/env bash
# The Linux Release job builds only the two entry points shipped to users.
# Also check the cache so a test dependency cannot silently return at configure time.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="${1:-$root/build/release}"
if ! grep -qx 'NEKO_BUILD_TESTS:BOOL=OFF' "$build_dir/CMakeCache.txt"; then
  echo "Release must configure with NEKO_BUILD_TESTS=OFF" >&2
  exit 1
fi

bin="$build_dir/bin"
outputs=("$bin"/*)
if [[ ! -x "$bin/neko_browser" || ! -x "$bin/neko_browser_gui" || ${#outputs[@]} -ne 2 ]]; then
  echo "Expected only neko_browser and neko_browser_gui in $bin, found:" >&2
  printf '  %s\n' "${outputs[@]}" >&2
  exit 1
fi
