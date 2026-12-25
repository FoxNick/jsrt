#!/usr/bin/env python3
"""Summarize a jsrt bench lane archive: per-workload median comparison."""
import json
import sys

path = sys.argv[1] if len(sys.argv) > 1 else 'lane.json'
with open(path) as fh:
    lane = json.load(fh)

names = list(lane['binaries'].keys())
if len(names) < 2:
    print('need at least two binaries in the lane')
    raise SystemExit(1)

base, cand = names[0], names[1]
base_s = lane['binaries'][base]['samples']
cand_s = lane['binaries'][cand]['samples']

print(f'baseline : {base}')
print(f'candidate: {cand}')
print(f'protocol : rounds={lane["protocol"]["rounds"]} '
      f'groupIters={lane["protocol"]["groupIters"]} stat={lane["protocol"]["statistic"]}')
print()
print(f'{"group":<12} {"workload":<16} {"base ns":>12} {"cand ns":>12} {"delta":>10}')
print('-' * 66)

rows = []
for group in base_s:
    for name in base_s[group]:
        if group not in cand_s or name not in cand_s[group]:
            continue
        b = base_s[group][name]['medianNs']
        c = cand_s[group][name]['medianNs']
        delta = (c - b) / b * 100 if b else 0.0
        rows.append((group, name, b, c, delta))
        print(f'{group:<12} {name:<16} {b:>12.1f} {c:>12.1f} {delta:>9.1f}%')

print()
faster = [r for r in rows if r[4] < -2]
slower = [r for r in rows if r[4] > 2]
print(f'faster (>2%): {len(faster)}   slower (>2%): {len(slower)}   unchanged: {len(rows) - len(faster) - len(slower)}')
for r in sorted(faster, key=lambda x: x[4])[:10]:
    print(f'  FASTER  {r[0]}/{r[1]}: {r[2]:.1f} -> {r[3]:.1f} ns ({r[4]:.1f}%)')
for r in sorted(slower, key=lambda x: -x[4])[:10]:
    print(f'  SLOWER  {r[0]}/{r[1]}: {r[2]:.1f} -> {r[3]:.1f} ns ({r[4]:.1f}%)')
