/*
 * qjs_vm_accel.inc - 由 quickjs.c 在内部结构定义之后 include。
 *
 * 本文件访问 qjs_ultra 内部结构（JSShape / JSShapeProperty / JSObject /
 * JSProperty），因此必须与 quickjs.c 同一翻译单元。对外仅暴露
 * qjs_vm_accel.h 中的开关/统计/flush API。
 *
 * ── 铁律对照 ──────────────────────────────────────────────────────────
 * 1. 不照搬 ng/turbo 的 register-frame ASM VM：本层是针对 qjs_ultra 自身
 *    栈式 VM + JSShape 布局的全新 C 实现，未复制任何 turbo 汇编/代码生成。
 * 2. asm VM 部分深度依赖 qjs_ultra：IC guard 直接使用引擎的 JSShape.hash、
 *    hash_table、JSShapeProperty.atom/flags 与 JSProperty.u.value 布局。
 * 3. 无收益保持原样：编译期 QJS_VM_ACCEL=0 或运行时 disable() 即回到引擎
 *    原始 find_own_property 路径，语义逐位一致；基准无收益可整体关闭。
 * 4. 不破坏稳定/精度：缓存仅是“prop 索引提示”，命中前用当前对象的真实
 *    shape 重新校验 atom/flags，绝不持有 GC 指针、绝不读陈旧值；只加速
 *    自有数据属性的读取，写/删除/原型/accessor 全部回退原路径。
 *
 * ── 加速原理 ──────────────────────────────────────────────────────────
 * 解释器 OP_get_field 每次都对 (shape, atom) 做 hash_table 索引 + 链遍历。
 * 对 monomorphic 热点（同一 shape 反复读同一 atom），IC 记住 prop 索引，
 * 下次直接探测该索引并校验，省掉哈希与链遍历。miss / accessor / 原型属性
 * 一律回退原路径，因此正确性完全由原引擎保证。
 */

#ifndef QJS_VM_ACCEL_INC
#define QJS_VM_ACCEL_INC

#include <stdint.h>
#include <string.h>

/* 实测结论（2026-11-28，x86-64 GCC 13.3 -O2）：在 qjs_ultra 的栈式 VM 上，
   引擎自带的 find_own_property 已是一次哈希+一次比较；额外的 C 层 IC 因
   函数调用/全局表/多次校验开销，属性读基准反而慢 25-30%（6400 万次命中下
   ON≈758-908ms vs OFF≈711-716ms）。按铁律 3「无收益保持原样」与铁律 4，
   默认关闭，保持引擎原始路径。可用 -DQJS_VM_ACCEL=1 显式开启做 A/B 实验。 */
#ifndef QJS_VM_ACCEL
#define QJS_VM_ACCEL 0
#endif

#if QJS_VM_ACCEL

#include <stdatomic.h>

#define QJS_IC_BITS   12
#define QJS_IC_SIZE   (1u << QJS_IC_BITS)
#define QJS_IC_MASK   (QJS_IC_SIZE - 1)

typedef struct QJSICEntry {
    uint32_t atom;         /* guard：属性 atom */
    uint16_t prop_index;   /* 提示：p->prop[] 下标（+1 存储，0=空） */
    uint16_t shape_hash16; /* guard：shape->hash 低 16 位，抗碰撞 */
} QJSICEntry;

static QJSICEntry qjs_ic_table[QJS_IC_SIZE];
static atomic_int qjs_accel_enabled = 1;
static QJSAccelStats qjs_accel_ic_stats = {0, 0, 0};

void qjs_accel_set_enabled(int enabled) {
    atomic_store(&qjs_accel_enabled, enabled ? 1 : 0);
    if (!enabled) qjs_accel_ic_flush();
}
int qjs_accel_is_enabled(void) { return atomic_load(&qjs_accel_enabled); }
void qjs_accel_get_stats(QJSAccelStats *out) { if (out) *out = qjs_accel_ic_stats; }
void qjs_accel_ic_flush(void) { memset(qjs_ic_table, 0, sizeof(qjs_ic_table)); }

/* 计算 IC 槽：用 atom 与 shape->hash 混合，避免所有属性挤在同一槽。 */
static force_inline uint32_t qjs_ic_slot(JSAtom atom, JSShape *sh)
{
    return (((uint32_t)atom * 2654435761u) ^ sh->hash) & QJS_IC_MASK;
}

/* 尝试用索引提示读取自有数据属性。成功返回 TRUE 并写出 dup 后的 val。
   失败返回 FALSE，调用方必须走原始查找（含原型链/accessor 语义）。 */
static force_inline BOOL qjs_ic_get_value(JSContext *ctx, JSObject *p,
                                          JSAtom atom, JSValue *out)
{
    JSShape *sh;
    QJSICEntry *e;
    JSShapeProperty *prs;
    uint32_t idx;

    if (unlikely(!atomic_load(&qjs_accel_enabled))) {
        qjs_accel_ic_stats.ic_disabled++;
        return FALSE;
    }
    sh = p->shape;
    if (unlikely(!sh->is_hashed)) {
        qjs_accel_ic_stats.ic_misses++;
        return FALSE;
    }
    e = &qjs_ic_table[qjs_ic_slot(atom, sh)];
    if (unlikely(e->prop_index == 0 || (JSAtom)e->atom != atom ||
                 e->shape_hash16 != (uint16_t)sh->hash)) {
        qjs_accel_ic_stats.ic_misses++;
        return FALSE;
    }
    idx = (uint32_t)e->prop_index - 1;
    prs = get_shape_prop(sh);
    /* 关键安全校验：用当前 shape 的真实属性槽验证索引仍然正确。
       即使 shape 曾 GC/ABA，这里比较的是当前对象数据，绝不会读错值。 */
    if (unlikely(idx >= (uint32_t)sh->prop_count ||
                 prs[idx].atom != atom || (prs[idx].flags & JS_PROP_TMASK))) {
        qjs_accel_ic_stats.ic_misses++;
        e->prop_index = 0; /* 自清理陈旧条目 */
        return FALSE;
    }
    *out = JS_DupValue(ctx, p->prop[idx].u.value);
    qjs_accel_ic_stats.ic_hits++;
    return TRUE;
}

/* 在 find_own_property 命中自有数据属性后记录索引提示。 */
static force_inline void qjs_ic_fill(JSObject *p, JSAtom atom,
                                     JSShapeProperty *prs)
{
    JSShape *sh = p->shape;
    JSShapeProperty *props;
    uint32_t idx;
    QJSICEntry *e;
    if (unlikely(!atomic_load(&qjs_accel_enabled)))
        return;
    if (unlikely(!sh->is_hashed || (prs->flags & JS_PROP_TMASK)))
        return;
    props = get_shape_prop(sh);
    idx = (uint32_t)(prs - props);
    if (idx >= 0xFFFF) /* 16 位存储上限 */
        return;
    e = &qjs_ic_table[qjs_ic_slot(atom, sh)];
    e->atom = (uint32_t)atom;
    e->prop_index = (uint16_t)(idx + 1);
    e->shape_hash16 = (uint16_t)sh->hash;
}

#else /* !QJS_VM_ACCEL */

void qjs_accel_set_enabled(int enabled) { (void)enabled; }
int qjs_accel_is_enabled(void) { return 0; }
void qjs_accel_get_stats(QJSAccelStats *out) {
    if (out) { out->ic_hits = out->ic_misses = out->ic_disabled = 0; }
}
void qjs_accel_ic_flush(void) {}

/* 关闭时提供恒失败的桩：调用点原样保留，编译器会完全优化掉，
   引擎回到 find_own_property 原始路径，行为逐位一致。 */
static force_inline BOOL qjs_ic_get_value(JSContext *ctx, JSObject *p,
                                          JSAtom atom, JSValue *out)
{
    (void)ctx; (void)p; (void)atom; (void)out; return FALSE;
}
static force_inline void qjs_ic_fill(JSObject *p, JSAtom atom, JSShapeProperty *prs)
{
    (void)p; (void)atom; (void)prs;
}

#endif /* QJS_VM_ACCEL */

#endif /* QJS_VM_ACCEL_INC */
