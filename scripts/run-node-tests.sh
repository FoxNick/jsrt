#!/bin/sh
# Run the jsrt node test suite against a given binary.
#
# Usage: scripts/run-node-tests.sh <path-to-jsrt-binary> [runner-prefix...]
#   Linux/Windows native:  scripts/run-node-tests.sh ./build/jsrt
#   Android real device:   scripts/run-node-tests.sh ./jsrt /apex/com.android.runtime/bin/linker64
#
# POSIX sh only: the Android system shell (mksh) has no bash.
#
# Notes:
#  - A failing test must NOT abort the loop (GitHub Actions `run:` uses `bash -e`,
#    which is why earlier failures were silent).
#  - Per-test timeout is enforced by a background watchdog because Android
#    /system/bin/timeout does not kill linker64 children.
set -u

BIN="${1:?usage: run-node-tests.sh <binary> [runner-prefix...]}"
shift || true
PREFIX="$*"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

TIMEOUT="${JSRT_TEST_TIMEOUT:-30}"
OUTDIR="${JSRT_TEST_OUTDIR:-/tmp/jsrt-node-tests}"
mkdir -p "$OUTDIR"

pass=0
fail=0
timeout_count=0
failed_list=""

run_one() {
  f="$1"
  base="$(basename "$f")"
  name="$(echo "$f" | sed 's|test/node/||; s|/|_|g')"
  out="$OUTDIR/$name.out"

  if [ "$base" = "test_compact_node_disabled.js" ]; then
    args="--no-compact-node"
  elif [ "$base" = "test_compact_node_esm.mjs" ]; then
    args="--compact-node"
  else
    args=""
  fi

  if [ -n "$PREFIX" ]; then
    $PREFIX "$BIN" $args "$f" >"$out" 2>&1 &
  else
    "$BIN" $args "$f" >"$out" 2>&1 &
  fi
  pid=$!

  ( sleep "$TIMEOUT"; kill -9 "$pid" 2>/dev/null ) &
  watchdog=$!

  wait "$pid"
  rc=$?
  kill "$watchdog" 2>/dev/null
  wait "$watchdog" 2>/dev/null

  if [ "$rc" -eq 0 ]; then
    pass=$((pass+1))
  elif [ "$rc" -eq 137 ] || [ "$rc" -eq 124 ]; then
    timeout_count=$((timeout_count+1))
    echo "TIMEOUT($rc) $f"
    tail -3 "$out" | sed 's/^/    /'
    failed_list="$failed_list
TIMEOUT $f"
  else
    fail=$((fail+1))
    echo "FAIL($rc) $f"
    tail -8 "$out" | sed 's/^/    /'
    failed_list="$failed_list
FAIL $f"
  fi
}

for f in $(find test/node -type f \( -name 'test_*.js' -o -name 'test_*.mjs' \) | sort); do
  run_one "$f"
done

echo "===== node test summary ====="
echo "PASS=$pass FAIL=$fail TIMEOUT=$timeout_count TOTAL=$((pass+fail+timeout_count))"
if [ -n "$failed_list" ]; then
  echo "----- non-passing tests -----"
  printf '%s\n' "$failed_list"
fi

if [ "$fail" -gt 0 ]; then exit 1; fi
if [ "${JSRT_STRICT_TIMEOUTS:-0}" = "1" ] && [ "$timeout_count" -gt 0 ]; then exit 1; fi
exit 0
