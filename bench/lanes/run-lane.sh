#!/usr/bin/env bash
# bench/lanes/run-lane.sh - run one jsrt performance lane and seal its evidence.
#
# Protocol (fixed, so a result is comparable across builds and machines):
#   * The lane runs the same workload script for every binary under test.
#   * Each workload group runs `rounds` measured rounds plus one discarded
#     warmup round; the reported number is the median round.
#   * The runner records the exact git commit, the binary identity (sha256),
#     the machine description and the raw samples.
#   * Every file in the archive is sealed with a lowercase sha256 entry under
#     a POSIX path relative to the archive root.
#
# Usage:
#   run-lane.sh --out DIR --binary PATH [--binary PATH ...] [--label NAME]
#               [--rounds N] [--group-iters N] [--groups a,b,c]
#
# Exit codes: 0 = lane completed and sealed, 2 = usage error,
#             3 = a measurement failed (incomplete evidence is never sealed).

set -u

OUT_DIR=""
BINARIES=()
LABEL="candidate"
ROUNDS=5
GROUP_ITERS=2000
BENCH_GROUPS="url,node-compat,startup"

while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT_DIR="$2"; shift 2 ;;
    --binary) BINARIES+=("$2"); shift 2 ;;
    --label) LABEL="$2"; shift 2 ;;
    --rounds) ROUNDS="$2"; shift 2 ;;
    --group-iters) GROUP_ITERS="$2"; shift 2 ;;
    --groups) BENCH_GROUPS="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [ -z "$OUT_DIR" ] || [ ${#BINARIES[@]} -eq 0 ]; then
  echo "usage: $0 --out DIR --binary PATH [--binary PATH ...]" >&2
  exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
WORKLOAD="$SCRIPT_DIR/workload.mjs"

mkdir -p "$OUT_DIR" || exit 2

# --- identity ---------------------------------------------------------------
COMMIT="$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
TREE_DIRTY="false"
if [ -n "$(git -C "$REPO_ROOT" status --porcelain 2>/dev/null)" ]; then
  TREE_DIRTY="true"
fi
KERNEL="$(uname -srm 2>/dev/null || echo unknown)"
ARCH="$(uname -m 2>/dev/null || echo unknown)"
CPUS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo unknown)"

# --- measurement ------------------------------------------------------------
STATUS="complete"
for binary in "${BINARIES[@]}"; do
  name="$(basename "$binary")"
  sha="$(sha256sum "$binary" 2>/dev/null | cut -d' ' -f1)"
  raw="$OUT_DIR/${name}.samples.json"
  if ! JSRT_BENCH_ROUNDS="$ROUNDS" JSRT_BENCH_GROUP_ITERS="$GROUP_ITERS" JSRT_BENCH_GROUPS="$BENCH_GROUPS" \
       "$binary" "$WORKLOAD" > "$raw" 2>"$OUT_DIR/${name}.stderr"; then
    STATUS="failed"
    echo "measurement failed for $binary" >&2
    break
  fi
  if ! python3 -c "import json,sys; json.load(open(sys.argv[1]))" "$raw" 2>/dev/null; then
    STATUS="failed"
    echo "measurement produced invalid JSON for $binary" >&2
    break
  fi
done

if [ "$STATUS" != "complete" ]; then
  echo "lane incomplete - refusing to seal" >&2
  exit 3
fi

# --- lane.json --------------------------------------------------------------
python3 - "$OUT_DIR" "$COMMIT" "$TREE_DIRTY" "$KERNEL" "$ARCH" "$CPUS" "$ROUNDS" "$GROUP_ITERS" "$BENCH_GROUPS" "$LABEL" <<'PY'
import json, os, sys, hashlib, datetime

(out_dir, commit, dirty, kernel, arch, cpus, rounds, group_iters, groups, label) = sys.argv[1:12]

samples = {}
for entry in sorted(os.listdir(out_dir)):
    if entry.endswith('.samples.json'):
        with open(os.path.join(out_dir, entry)) as fh:
            samples[entry[:-len('.samples.json')]] = json.load(fh)

lane = {
    "schema": "jsrt-bench-lane-v1",
    "lane": "startup-url-nodecompat",
    "status": "complete",
    "startedAt": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "origin": {
        "commit": commit,
        "treeClean": dirty != "true",
        "label": label,
    },
    "machine": {
        "kernel": kernel,
        "architecture": arch,
        "logicalCpus": int(cpus) if cpus.isdigit() else cpus,
    },
    "protocol": {
        "rounds": int(rounds),
        "groupIters": int(group_iters),
        "groups": groups.split(','),
        "statistic": "median",
        "timer": "process.hrtime.bigint()",
        "warmupRounds": 1,
    },
    "binaries": {
        name: {
            "sha256": hashlib.sha256(open(os.path.join(out_dir, name), 'rb').read()).hexdigest()
            if os.path.exists(os.path.join(out_dir, name))
            else None,
            "samples": data.get("groups", {}),
        }
        for name, data in samples.items()
    },
}

with open(os.path.join(out_dir, 'lane.json'), 'w') as fh:
    json.dump(lane, fh, indent=2, sort_keys=True)
    fh.write('\n')
PY

# --- seal -------------------------------------------------------------------
(
  cd "$OUT_DIR" || exit 3
  find . -type f ! -name 'sha256sums.txt' -print0 \
    | LC_ALL=C sort -z \
    | xargs -0 sha256sum > sha256sums.txt
)

echo "lane sealed: $OUT_DIR"
ls -1 "$OUT_DIR"
