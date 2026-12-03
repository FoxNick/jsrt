"""Complete original GNU C string owners with actual target types."""

import hashlib, json, re
from c_workers import module, replace_one
from string_workers import generate as shared


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def probe_types(source, text, names):
    names += [
        ("STRING_FLAGS_OFFSET", "offsetof(JSString,hash_next)-sizeof(uint32_t)"),
        ("OFF_JSMallocBlockHeader_u_block_idx", "offsetof(JSMallocBlockHeader,u.block_idx)"),
        ("OFF_JSMallocBlockHeader_block_size_idx", "offsetof(JSMallocBlockHeader,block_size_idx)"),
    ]
    text += '\n#pragma GCC diagnostic push\n#pragma GCC diagnostic ignored "-Woverflow"\n'
    for name, init in [
        ("len", ".len=-1"),
        ("kind", ".kind=-1"),
        ("nonnormal", ".kind=-1,.atom_type=-1"),
    ]:
        text += (
            '__attribute__((used,section(".qjs.arm.string_'
            + name
            + '"))) const JSString qjs_arm_string_'
            + name
            + "={"
            + init
            + "};\n"
        )
    text += "#pragma GCC diagnostic pop\n"
    return text, names


def generate(source, output, core, layout, enabled):
    cp = source / "src/arm64/linux/abi/strings.json"
    contract = json.loads(cp.read_text())
    for n, h in contract["source_owners"].items():
        if sha(source / n) != h:
            raise ValueError("Review complete string source owner: " + n)
    if enabled:
        core, record = shared(source, output, core, module(source, "object-adapter-c"), layout)
        p = output / "quickjs-linux-strings.h"
        t = p.read_text()
        for signature, index in [
            ("LINUX_STRING_CODE int JS_FrameStringIndexStep(JSFrameRegisterState *state)", 3),
            ("LINUX_STRING_CODE int JS_FrameAddLocalString(JSFrameRegisterState *state)", 4),
            ("LINUX_STRING_CODE int JS_FrameLinuxStringAdd(JSFrameRegisterState *state)", 5),
            ("LINUX_STRING_CODE JSValue JS_FrameSmallCharNew(JSContext *ctx, uint16_t c)", 6),
        ]:
            start = signature + "\n{"
            t = replace_one(
                t,
                start,
                start
                + "\n#ifdef QJS_AARCH64_VM_INSTRUMENT\n    ++qjs_aarch64_string_counters["
                + str(index)
                + "];\n#endif",
                "actual source-owned string entry count",
            )
        t = (
            '#ifdef QJS_AARCH64_VM_INSTRUMENT\n__thread uint64_t qjs_aarch64_string_counters[8] __attribute__((visibility("hidden"),tls_model("local-exec")));\n__attribute__((visibility("hidden"),noipa)) void qjs_aarch64_vm_string_counts(uint64_t out[8]){memcpy(out,qjs_aarch64_string_counters,sizeof(qjs_aarch64_string_counters));}\n#endif\n'
            + t
        )
        t += '\n#include "interpreter-aarch64-values.h"\n'
        for n in ("JS_FrameLinuxStringAdd", "JS_FrameAddLocalString", "JS_FrameStringIndexStep"):
            t += (
                "_Static_assert(__builtin_types_compatible_p(__typeof__(&"
                + n
                + '),int (*)(JSFrameRegisterState*)),"actual target string C state ABI");\n'
            )
        t += '_Static_assert(__builtin_types_compatible_p(__typeof__(&JS_FrameSharedConcatRope),JSValue (*)(JSContext*,JSValue,JSValue)),"actual target string aggregate ABI");\n'

        # AArch64 native fast path for o[k] with a dynamic string key. Kept in
        # this generator wrapper rather than the shared boundary source because
        # that source is sha-pinned by the cross-target ABI contract. The helper
        # is PURE: it only performs the policy check and calls the pure
        # js_try_get_property_string lookup, producing out on a hit; it never
        # touches state or calls back into any slow entry. The caller
        # (JS_FrameInterpSlow, injected by literals.py) owns the stack writeback
        # and, on a miss, simply falls through to the original slow path. This
        # avoids any recursion through JS_FrameInterpSlow.
        obj_key_fn = r"""
/* Process policy: 0=unconfigured, 1=enabled, 2=disabled(QJS_DISABLE_OBJ_STRING_KEY_FAST). */
static _Atomic unsigned char qjs_aarch64_obj_strkey_mode
    __attribute__((section(".bss.qjs_strings")));

/* Pure lookup for o[k] with a dynamic string key on an ordinary object.
 * Returns true and sets *out on a hit; leaves all state untouched on a miss.
 * js_try_get_property_string is pure (js_dup result / JS_FreeValue key; no JS,
 * alloc, throw or GC) and compiled into this same translation unit. */
LINUX_STRING_CODE int JS_AArch64TryObjStringKey(JSFrameRegisterState *state, JSValue *out)
{
    JSFrame *frame = state->frame;
    JSContext *ctx = frame->bytecode->realm;
    JSValue *sp = state->sp;
    if (linux_string_policy(&qjs_aarch64_obj_strkey_mode,
                            "QJS_DISABLE_OBJ_STRING_KEY_FAST") != 1)
        return 0;
    return js_try_get_property_string(ctx, sp[-2], sp[-1], out) ? 1 : 0;
}

"""
        signature = "LINUX_STRING_CODE int JS_FrameLinuxStringSlow(JSFrameRegisterState *state)"
        t = replace_one(t, signature, obj_key_fn + signature, "aarch64 obj-string-key fn insertion")
        t += "#undef LINUX_STRING_CODE\n"
        p.write_text(t)
        record.update(
            enabled=True, generated_sha256=sha(p), frame_growth=0, state_growth=0, runtime_growth=0
        )
    else:
        (output / "quickjs-linux-strings.h").write_text("/* String workers compiled OFF. */\n")
        record = dict(enabled=False, entries=[])
    record.update(
        source_owners=contract["source_owners"],
        contract_sha256=sha(cp),
        generator_sha256=sha(source / "tools/arm64/workers/strings.py"),
        native_byte_append_complete=bool(layout.get("native_string_append")),
        whole_qualification=False,
    )
    (output / "STRING-WORKERS.json").write_text(json.dumps(record, indent=2) + "\n")
    return core, record
