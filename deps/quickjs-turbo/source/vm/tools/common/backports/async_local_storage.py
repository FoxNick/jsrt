"""AsyncLocalStorage snapshot propagation overlay for pinned QuickJS-NG 0.18.0.

Mirrors the capsid ALS-ISO-01 engine mechanism (patches/txiki/0010): one
snapshot slot on JSContext (struct tail), JSJobEntry carries the snapshot of
its creator, JS_ExecutePendingJob installs it for the job's duration, promise
reactions capture the snapshot at .then() time and move it into the settle
job. Fast lanes that bypass JS_EnqueueJob are gated on
JS_IsUndefined(ctx->current_als_snapshot) and pool-recycled entries get an
explicit JS_UNDEFINED snapshot. Semantics for the jsrt AsyncLocalStorage
host implementation (snapshot = one JS Map).

quickjs.c edits stay logical-line-neutral so the native creator-call and
object adapters retain identical upstream line tables. The fast-path
functions live in vm/src/common/*.inc sources: capsid patches those vendor
files directly; here the patched copies are emitted under
<build>/generated/backports/src/... which the declared BEFORE include
directory resolves first (turbo-runtime.inc quotes framework-fastpaths.inc
relative to its own directory; quickjs.c quotes async-output.inc and hits
the -I path). Shadow writes are skipped when content is unchanged so
dependency mtimes stay stable. MIT.
"""

from pathlib import Path

from keyed_async import replace_exact_lines

# .inc sources patched via build-tree shadow copies (originals stay pristine).
INC_SHADOWS = {
    "src/common/internal/fast-promise.inc": [
        # js_async_promise_try_attach_pending gate: no direct attach while a
        # snapshot is installed.
        (
            "    if (unlikely(ctx->link.next != ctx->link.prev || !js_async_promise_proto_ctor_std(ctx)))\n"
            "        return 0;\n",
            "    if (unlikely(!JS_IsUndefined(ctx->current_als_snapshot) || ctx->link.next != ctx->link.prev || !js_async_promise_proto_ctor_std(ctx)))\n"
            "        return 0;\n",
        ),
        # qjs_async_direct_reaction_fire, same-realm branch (argc merge).
        (
            "        job->ctx = ctx;\n"
            "        job->job_func = js_async_func_fast_resume_job;\n"
            "        job->argc = 2;\n"
            "        job->argv[0] = JS_MKPTR(is_reject ? JS_TAG_BOOL : JS_TAG_INT, as);\n",
            "        job->ctx = ctx;\n"
            "        job->job_func = js_async_func_fast_resume_job;\n"
            "        job->argc = 2; job->als_snapshot = JS_UNDEFINED;\n"
            "        job->argv[0] = JS_MKPTR(is_reject ? JS_TAG_BOOL : JS_TAG_INT, as);\n",
        ),
        # qjs_async_direct_reaction_fire, cross-realm branch (argc merge).
        (
            "        job->ctx = ac;\n"
            "        job->job_func = js_async_func_fast_resume_job;\n"
            "        job->argc = 3;\n"
            "        job->argv[0] = JS_MKPTR(is_reject ? JS_TAG_BOOL : JS_TAG_INT, as);\n",
            "        job->ctx = ac;\n"
            "        job->job_func = js_async_func_fast_resume_job;\n"
            "        job->argc = 3; job->als_snapshot = JS_UNDEFINED;\n"
            "        job->argv[0] = JS_MKPTR(is_reject ? JS_TAG_BOOL : JS_TAG_INT, as);\n",
        ),
        # Pooled reaction slots are recycled without field resets: explicit
        # UNDEFINED snapshots for the direct await reactions.
        (
            "    rd0->handler = JS_MKPTR(JS_TAG_UNINITIALIZED, s);\n",
            "    rd0->handler = JS_MKPTR(JS_TAG_UNINITIALIZED, s); rd0->als_snapshot = JS_UNDEFINED;\n",
        ),
        (
            "    rd1->handler = JS_MKPTR(JS_TAG_UNINITIALIZED, s);\n",
            "    rd1->handler = JS_MKPTR(JS_TAG_UNINITIALIZED, s); rd1->als_snapshot = JS_UNDEFINED;\n",
        ),
    ],
    "src/common/jit/tjit_promise_coro.inc": [
        # tjit_try_await_pending_afunc gate: snapshot active -> standard await
        # (perform_promise_then captures the reaction snapshot and moves it
        # into the resume job). Without this gate this fast path bypasses
        # ALS propagation entirely.
        (
            "    if (unlikely(!jrt || !jrt->enabled || !qjs_tjit_pools_allowed(rt) || rt->promise_hook ||\n"
            "                 ctx->link.next != ctx->link.prev || !JS_IsObject(value)))\n",
            "    if (unlikely(!jrt || !jrt->enabled || !qjs_tjit_pools_allowed(rt) || rt->promise_hook ||\n"
            "                 !JS_IsUndefined(ctx->current_als_snapshot) || ctx->link.next != ctx->link.prev || !JS_IsObject(value)))\n",
        ),
        # Pool-recycled job entry: explicit snapshot init for coro reactions.
        (
            "        j->argc = 2;\n"
            "        j->argv[0] = rd->handler;\n",
            "        j->argc = 2; j->als_snapshot = JS_UNDEFINED;\n"
            "        j->argv[0] = rd->handler;\n",
        ),
    ],
    "src/common/promise/async-output.inc": [
        # js_async_function_await_fast gate: snapshot active -> standard path.
        (
            "    if (unlikely(ctx->rt->promise_hook || js_check_stack_overflow(ctx->rt, 4096) ||\n"
            "                 !JS_IsObject(ctx->promise_ctor)))\n"
            "        return 0;\n",
            "    if (unlikely(ctx->rt->promise_hook || !JS_IsUndefined(ctx->current_als_snapshot) || js_check_stack_overflow(ctx->rt, 4096) ||\n"
            "                 !JS_IsObject(ctx->promise_ctor)))\n"
            "        return 0;\n",
        ),
        # Pool-recycled job entry: explicit snapshot init (argc merge).
        (
            "    job->argc = 2;\n"
            "    job->argv[0] =\n",
            "    job->argc = 2; job->als_snapshot = JS_UNDEFINED;\n"
            "    job->argv[0] =\n",
        ),
    ],
}


def _write_shadow(build_root, rel, data):
    shadow = Path(build_root) / "generated" / "backports" / rel
    shadow.parent.mkdir(parents=True, exist_ok=True)
    if shadow.is_file() and shadow.read_text(encoding="utf-8") == data:
        return shadow  # unchanged content: keep mtime stable for make/ninja
    shadow.write_text(data, encoding="utf-8")
    return shadow


def core_overlay(text, source_root=None, build_root=None):
    before_lines = text.count("\n")

    # ---- 1. JSContext tail slot (density hooks already extended this line) ----
    text = replace_exact_lines(
        text,
        "const char *filename, int line, int flags, int scope_idx);\n    void *user_opaque; uint8_t disallow_dynamic_code; uint32_t ext_ref_count;",
        "const char *filename, int line, int flags, int scope_idx);\n    void *user_opaque; uint8_t disallow_dynamic_code; uint32_t ext_ref_count; JSValue current_als_snapshot;",
    )

    # ---- 2. JSJobEntry snapshot field (merge onto argc line) ----
    text = replace_exact_lines(
        text,
        "typedef struct JSJobEntry {\n"
        "    struct list_head link;\n"
        "    JSContext *ctx;\n"
        "    JSJobFunc *job_func;\n"
        "    int argc;\n"
        "    JSValue argv[];\n"
        "} JSJobEntry;",
        "typedef struct JSJobEntry {\n"
        "    struct list_head link;\n"
        "    JSContext *ctx;\n"
        "    JSJobFunc *job_func;\n"
        "    int argc; JSValue als_snapshot;\n"
        "    JSValue argv[];\n"
        "} JSJobEntry;",
    )

    # ---- 3. JS_EnqueueJob captures the creator's snapshot (capsid ex3 default) ----
    text = replace_exact_lines(
        text,
        "    e->ctx = ctx;\n"
        "    e->job_func = job_func;\n"
        "    e->argc = argc;\n"
        "    for(i = 0; i < argc; i++) {",
        "    e->ctx = ctx;\n"
        "    e->job_func = job_func;\n"
        "    e->argc = argc; e->als_snapshot = js_dup(ctx->current_als_snapshot);\n"
        "    for(i = 0; i < argc; i++) {",
    )

    # ---- 4. JS_ExecutePendingJob installs/restores the snapshot ----
    text = replace_exact_lines(
        text,
        "    /* get the first pending job and execute it */\n"
        "    e = list_entry(rt->job_list.next, JSJobEntry, link);\n"
        "    list_del(&e->link);\n"
        "    ctx = e->ctx;\n"
        "    res = e->job_func(e->ctx, e->argc, vc(e->argv));\n",
        "    /* get the first pending job and execute it */\n"
        "    e = list_entry(rt->job_list.next, JSJobEntry, link);\n"
        "    list_del(&e->link);\n"
        "    ctx = e->ctx;\n"
        "    { JSValue _als_prev = ctx->current_als_snapshot; ctx->current_als_snapshot = e->als_snapshot; e->als_snapshot = JS_UNDEFINED; res = e->job_func(e->ctx, e->argc, vc(e->argv)); JS_FreeValue(ctx, ctx->current_als_snapshot); ctx->current_als_snapshot = _als_prev; }\n",
    )

    # ---- 5. JS_FreeRuntime job teardown frees the entry snapshot ----
    # Upstream turbo.5+ fast_pools_overlay folds this loop into one line.
    text = replace_exact_lines(
        text,
        "        for(i = 0; i < e->argc; i++) JS_FreeValueRT(rt, e->argv[i]);\n",
        "        JS_FreeValueRT(rt, e->als_snapshot); for(i = 0; i < e->argc; i++) JS_FreeValueRT(rt, e->argv[i]);\n",
    )

    # ---- 6. Context init/mark/free ----
    text = replace_exact_lines(
        text,
        "    ctx->error_stack_trace_limit = js_int32(10);\n",
        "    ctx->error_stack_trace_limit = js_int32(10); ctx->current_als_snapshot = JS_UNDEFINED;\n",
    )
    text = replace_exact_lines(
        text,
        "    JS_MarkValue(rt, ctx->global_obj, mark_func);\n"
        "    JS_MarkValue(rt, ctx->global_var_obj, mark_func);\n",
        "    JS_MarkValue(rt, ctx->global_obj, mark_func);\n"
        "    JS_MarkValue(rt, ctx->global_var_obj, mark_func); JS_MarkValue(rt, ctx->current_als_snapshot, mark_func);\n",
    )
    text = replace_exact_lines(
        text,
        "    js_len_cache_clear(rt); js_property_ic_context_free(ctx); JS_FreeValue(ctx, ctx->global_obj);\n"
        "    JS_FreeValue(ctx, ctx->global_var_obj);\n",
        "    js_len_cache_clear(rt); js_property_ic_context_free(ctx); JS_FreeValue(ctx, ctx->global_obj);\n"
        "    JS_FreeValue(ctx, ctx->global_var_obj); JS_FreeValue(ctx, ctx->current_als_snapshot); ctx->current_als_snapshot = JS_UNDEFINED;\n",
    )

    # ---- 7. Public C API (capsid ALS-ISO-01; merged onto the keyed_async
    # dup/free-context line to stay line-neutral) ----
    text = replace_exact_lines(
        text,
        "static inline JSContext *qjs_dup_context_internal(JSContext *ctx) { JS_REF_COUNT(ctx)++; return ctx; } static void qjs_free_context_internal(JSContext *ctx) { if (--JS_REF_COUNT(ctx) == 0) { JS_REF_COUNT(ctx) = 1; JS_FreeContext(ctx); } } JSRuntime *JS_GetRuntime(JSContext *ctx) { return ctx->rt; }\n",
        "static inline JSContext *qjs_dup_context_internal(JSContext *ctx) { JS_REF_COUNT(ctx)++; return ctx; } static void qjs_free_context_internal(JSContext *ctx) { if (--JS_REF_COUNT(ctx) == 0) { JS_REF_COUNT(ctx) = 1; JS_FreeContext(ctx); } } JSRuntime *JS_GetRuntime(JSContext *ctx) { return ctx->rt; } JSValue JS_GetAsyncLocalSnapshot(JSContext *ctx) { return js_dup(ctx->current_als_snapshot); } JSValue JS_SwapAsyncLocalSnapshot(JSContext *ctx, JSValue new_snapshot) { JSValue prev = ctx->current_als_snapshot; ctx->current_als_snapshot = new_snapshot; return prev; }\n",
    )

    # ---- 8. Promise reaction data ----
    # Struct field (merge onto handler line).
    text = replace_exact_lines(
        text,
        "typedef struct JSPromiseReactionData {\n"
        "    struct list_head link; /* not used in promise_reaction_job */\n"
        "    JSValue resolving_funcs[2];\n"
        "    JSValue handler;\n"
        "} JSPromiseReactionData;",
        "typedef struct JSPromiseReactionData {\n"
        "    struct list_head link; /* not used in promise_reaction_job */\n"
        "    JSValue resolving_funcs[2];\n"
        "    JSValue handler; JSValue als_snapshot;\n"
        "} JSPromiseReactionData;",
    )
    # promise_reaction_data_free (keyed_async + optional baseline_jit form).
    text = replace_exact_lines(
        text,
        "    JS_FreeValueRT(rt, rd->handler);\n"
        "    js_free_rt(rt, rd); }",
        "    JS_FreeValueRT(rt, rd->handler); JS_FreeValueRT(rt, rd->als_snapshot);\n"
        "    js_free_rt(rt, rd); }",
    )
    # perform_promise_then: capture the .then() caller's snapshot.
    text = replace_exact_lines(
        text,
        "        rd->handler = js_dup(handler);\n"
        "        rd_array[i] = rd;\n",
        "        rd->handler = js_dup(handler); rd->als_snapshot = js_dup(ctx->current_als_snapshot);\n"
        "        rd_array[i] = rd;\n",
    )
    # fulfill_or_reject_promise: move the reaction snapshot into the job entry.
    text = replace_exact_lines(
        text,
        "        args[4] = value;\n"
        "        js_enqueue_reaction(ctx, promise_reaction_job, args);\n",
        "        args[4] = value;\n"
        "        JSValue _als_mv = rd->als_snapshot; rd->als_snapshot = JS_UNDEFINED; { int _als_err = js_enqueue_reaction(ctx, promise_reaction_job, args); if (_als_err == 0) { JSJobEntry *_als_last = list_entry(ctx->rt->job_list.prev, JSJobEntry, link); JS_FreeValue(ctx, _als_last->als_snapshot); _als_last->als_snapshot = _als_mv; } else JS_FreeValue(ctx, _als_mv); }\n",
    )
    # perform_promise_then, already-settled promise: same move.
    text = replace_exact_lines(
        text,
        "        args[4] = s->promise_result;\n"
        "        js_enqueue_reaction(ctx, promise_reaction_job, args);\n",
        "        args[4] = s->promise_result;\n"
        "        JSValue _als_mv = rd->als_snapshot; rd->als_snapshot = JS_UNDEFINED; { int _als_err = js_enqueue_reaction(ctx, promise_reaction_job, args); if (_als_err == 0) { JSJobEntry *_als_last = list_entry(ctx->rt->job_list.prev, JSJobEntry, link); JS_FreeValue(ctx, _als_last->als_snapshot); _als_last->als_snapshot = _als_mv; } else JS_FreeValue(ctx, _als_mv); }\n",
    )
    # js_promise_mark keeps pending reactions alive.
    text = replace_exact_lines(
        text,
        "            JS_MarkValue(rt, rd->handler, mark_func); }\n",
        "            JS_MarkValue(rt, rd->handler, mark_func); JS_MarkValue(rt, rd->als_snapshot, mark_func); }\n",
    )

    # ---- 9. Generated async-generator await fast lane: gate + pool init ----
    text = replace_exact_lines(
        text,
        "    if (likely(!ctx->rt->promise_hook && !js_check_stack_overflow(ctx->rt, 4096) && JS_IsObject(ctx->promise_ctor))) { JSValueConst _rv = value;",
        "    if (likely(!ctx->rt->promise_hook && JS_IsUndefined(ctx->current_als_snapshot) && !js_check_stack_overflow(ctx->rt, 4096) && JS_IsObject(ctx->promise_ctor))) { JSValueConst _rv = value;",
    )
    text = replace_exact_lines(
        text,
        " _j->ctx = ctx; _j->job_func = js_async_gen_core_resume_job; _j->argc = 2; _j->argv[0] = js_dup(JS_MKPTR(JS_TAG_OBJECT, s->generator));",
        " _j->ctx = ctx; _j->job_func = js_async_gen_core_resume_job; _j->argc = 2; _j->als_snapshot = JS_UNDEFINED; _j->argv[0] = js_dup(JS_MKPTR(JS_TAG_OBJECT, s->generator));",
    )

    if text.count("\n") != before_lines:
        raise ValueError("async-local-storage overlay changed logical line count")

    # ---- 10. Fast-path .inc shadows (capsid-style vendor patches, emitted
    # into the declared BEFORE include directory; originals stay pristine) ----
    if source_root is not None and build_root is not None:
        for rel, pairs in INC_SHADOWS.items():
            src = Path(source_root) / rel
            data = src.read_text(encoding="utf-8")
            before = data.count("\n")
            for old, new in pairs:
                if data.count(old) != 1:
                    raise ValueError("ALS inc anchor changed: " + rel + ": " + old[:80])
                data = data.replace(old, new, 1)
            if data.count("\n") != before:
                raise ValueError("ALS inc overlay changed line count: " + rel)
            _write_shadow(build_root, rel, data)

    return text
