#!/usr/bin/env bash
# Sync engine files from quickjs-turbo upstream by GitHub REST API with blob SHA verification.
#
# Usage: scripts/sync-upstream.sh <base-sha> <target-sha> [config-file]
#   base-sha / target-sha: short or full commit SHA on rowanellis-113/quickjs-turbo
#   config-file: optional file listing additional explicit paths (defaults to compare API)
#
# The upstream tree is `vm/...`; in Jsrt it lives at `deps/quickjs-turbo/source/vm/...`.
# Every downloaded blob is verified with `git hash-object` against the upstream blob SHA.
# Local customizations (TJIT unique-key fix, NDK bigint fix, ALS backports, pinned SHAs)
# must be re-applied after sync; see docs/REPOSITORIES-AND-WORKFLOW.md.
set -euo pipefail

BASE="${1:?usage: sync-upstream.sh <base-sha> <target-sha>}"
TARGET="${2:?usage: sync-upstream.sh <base-sha> <target-sha>}"
GITHUB_TOKEN="${GITHUB_TOKEN:-${GH_TOKEN:-}}"
UP="rowanellis-113/quickjs-turbo"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

python3 - "$BASE" "$TARGET" "$UP" "$ROOT" "$GITHUB_TOKEN" <<'PY'
import json, base64, urllib.request, os, subprocess, sys

base, target, up, root, token = sys.argv[1:6]
headers = {'Accept': 'application/vnd.github+json', 'User-Agent': 'jsrt-sync'}
if token:
    headers['Authorization'] = 'token ' + token

def api(u):
    req = urllib.request.Request(u, headers=headers)
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)

cmp = api(f'https://api.github.com/repos/{up}/compare/{base}...{target}')
files = cmp['files']
ok = 0
for f in files:
    p, st, sha = f['filename'], f['status'], f['sha']
    dst = os.path.join(root, 'deps/quickjs-turbo/source', p)
    if st == 'removed':
        if os.path.exists(dst):
            os.remove(dst)
        ok += 1
        continue
    b = api(f'https://api.github.com/repos/{up}/git/blobs/{sha}')
    raw = base64.b64decode(b['content'])
    got = subprocess.check_output(['git', 'hash-object', '--stdin'], input=raw).decode().strip()
    assert got == sha, f'sha mismatch {p}: {got} != {sha}'
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, 'wb') as out:
        out.write(raw)
    ok += 1
print(f'SYNCED {ok} files ({base} -> {target}), all SHA-verified')
PY
