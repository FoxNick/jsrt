"""Local performance hotfixes for upstream TJIT fast paths (build-tree .inc shadows).

This is upstream 3bb930c/e29067c behavior; vendored upstream files remain
pristine so ABI/SHA contracts and line tables stay unchanged.

tjit_fast_json_parse allocates + memsets a per-call ~7.7KB TJitJsonParser
(64 shape templates + 256 atom slots) on the stack. For short JSON inputs the
fixed cost exceeds the standard JS_ParseJSON_internal path; decline fast
parsing below 512 bytes.

The separate upstream 256 KiB string accumulator cap in tjit_ic_stubs.inc is
documented below but intentionally not patched: lifting it exposes a heap
corruption in the in-place append path on glibc.
"""

from pathlib import Path

INC_SHADOWS = {
    "src/common/jit/tjit_json_fast.inc": [
        (
            "    const uint8_t *buf = str8(str_p);\n"
            "    size_t len = (size_t)str_p->len;\n"
            "    /* Verify pure 7-bit ASCII in 8-byte SWAR chunks so zero UTF-8 transcoding is needed! */\n",
            "    const uint8_t *buf = str8(str_p);\n"
            "    size_t len = (size_t)str_p->len; if (len < 512u) { JS_FreeValue(ctx, flat_rope); return JS_UNDEFINED; }\n"
            "    /* Verify pure 7-bit ASCII in 8-byte SWAR chunks so zero UTF-8 transcoding is needed! */\n",
        ),
    ],
    "src/common/jit/tjit_ic_stubs.inc": [
        # NOTE: The 256 KiB cap (`nlen <= 262144u`) in tjit_slow_add and
        # tjit_slow_add_loc is intentionally kept as-is. Raising it (with or
        # without enlarging geometric capacity) lets long `loc += str` loops
        # enter an in-place path that over-reports malloc slack and corrupts
        # the heap on glibc (reproduced at 300000 chars). Left to upstream.
    ],

}


def apply_shadows(source_root, build_root):
    """Emit line-neutral, content-stable shadow copies under <build>/generated/backports/src."""
    for rel, pairs in INC_SHADOWS.items():
        src = Path(source_root) / rel
        before = src.read_text(encoding="utf-8")
        data = before
        for old, new in pairs:
            if data.count(old) != 1:
                raise ValueError("perf hotfix anchor changed: " + rel + ": " + old[:90])
            data = data.replace(old, new, 1)
        if data.count("\n") != before.count("\n"):
            raise ValueError("perf hotfix overlay changed line count: " + rel)
        shadow = Path(build_root) / "generated" / "backports" / rel
        shadow.parent.mkdir(parents=True, exist_ok=True)
        if not shadow.is_file() or shadow.read_text(encoding="utf-8") != data:
            shadow.write_text(data, encoding="utf-8")
