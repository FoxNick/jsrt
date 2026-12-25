#!/bin/bash
# Interleaved A/B measurement (capsid protocol: alternate sides, discard warmup).
# Usage: ab_interleave.sh BIN_A BIN_B REPEATS SCRIPT [args...]
A="$1"; B="$2"; N="$3"; shift 3
echo "A=$A"
echo "B=$B"
for i in $(seq 1 "$N"); do
  a=$("$A" "$@" 2>/dev/null | tail -1)
  b=$("$B" "$@" 2>/dev/null | tail -1)
  echo "round $i  A: $a"
  echo "round $i  B: $b"
done
