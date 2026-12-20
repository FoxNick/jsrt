/*
 * perf_hooks_ext.c - perf_hooks APIs not covered by the core Performance object:
 *   createHistogram(), eventLoopUtilization(), monitorEventLoopDelay(), Performance
 *
 * Built on libuv's uv_metrics_idle_time (event loop utilization) and a plain
 * in-C histogram for delay monitoring.
 */

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <uv.h>
#include <quickjs.h>
#include "quickjs-compat.h"
#include "../runtime.h"
#include "perf_hooks_ext.h"

/* ============ Histogram (createHistogram) ============ */
/* Fixed logarithmic bucket histogram, mirroring Node's histogram shape well
 * enough for percentile/mean/min/max/count queries. */
typedef struct {
  uint64_t count;
  uint64_t min, max;
  double sum;
  uint64_t buckets[64];   /* index = floor(log2(value)) */
} Histogram;

static Histogram* hist_get(JSContext* ctx, JSValueConst obj) {
  JSValue v = JS_GetPropertyStr(ctx, obj, "_hist");
  int64_t p = 0;
  if (!JS_IsUndefined(v)) JS_ToInt64(ctx, &p, v);
  JS_FreeValue(ctx, v);
  return (Histogram*)(uintptr_t)p;
}

static JSValue hist_record(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  Histogram* h = hist_get(ctx, this_val);
  if (!h || argc < 1) return JS_DupValue(ctx, this_val);
  int64_t v = 0;
  if (JS_ToInt64(ctx, &v, argv[0]) < 0) v = 0;
  if (v < 0) v = 0;
  uint64_t uv = (uint64_t)v;
  h->count++;
  h->sum += (double)uv;
  if (uv < h->min) h->min = uv;
  if (uv > h->max) h->max = uv;
  unsigned idx = 0;
  uint64_t t = uv;
  while (t >>= 1) idx++;
  if (idx >= 64) idx = 63;
  h->buckets[idx]++;
  return JS_DupValue(ctx, this_val);
}
static JSValue hist_reset(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  Histogram* h = hist_get(ctx, this_val);
  if (h) memset(h, 0, sizeof(*h));
  return JS_UNDEFINED;
}
static JSValue hist_count(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  Histogram* h = hist_get(ctx, this_val);
  return JS_NewInt64(ctx, h ? (int64_t)h->count : 0);
}
static JSValue hist_min(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  Histogram* h = hist_get(ctx, this_val);
  return JS_NewInt64(ctx, h ? (int64_t)h->min : 0);
}
static JSValue hist_max(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  Histogram* h = hist_get(ctx, this_val);
  return JS_NewInt64(ctx, h ? (int64_t)h->max : 0);
}
static JSValue hist_mean(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  Histogram* h = hist_get(ctx, this_val);
  return JS_NewFloat64(ctx, (h && h->count) ? (h->sum / (double)h->count) : 0);
}
static JSValue hist_percentile(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  Histogram* h = hist_get(ctx, this_val);
  double p = 50;
  if (argc > 0) JS_ToFloat64(ctx, &p, argv[0]);
  if (p < 0) p = 0;
  if (p > 100) p = 100;
  if (!h || h->count == 0) return JS_NewInt64(ctx, 0);
  uint64_t target = (uint64_t)ceil((p / 100.0) * (double)h->count);
  if (target == 0) target = 1;
  uint64_t acc = 0;
  for (unsigned i = 0; i < 64; i++) {
    acc += h->buckets[i];
    if (acc >= target) return JS_NewInt64(ctx, (int64_t)((uint64_t)1 << i));
  }
  return JS_NewInt64(ctx, (int64_t)h->max);
}
static JSValue hist_exceeds(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  Histogram* h = hist_get(ctx, this_val);
  int64_t bound = 0;
  if (argc > 0) JS_ToInt64(ctx, &bound, argv[0]);
  if (!h) return JS_NewInt64(ctx, 0);
  uint64_t acc = 0;
  for (unsigned i = 0; i < 64; i++)
    if (((uint64_t)1 << i) > (uint64_t)bound) acc += h->buckets[i];
  return JS_NewInt64(ctx, (int64_t)acc);
}

static JSValue create_histogram(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val; (void)argc; (void)argv;
  Histogram* h = (Histogram*)calloc(1, sizeof(Histogram));
  if (!h) return JS_ThrowOutOfMemory(ctx);
  h->min = UINT64_MAX;
  JSValue obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "_hist", JS_NewInt64(ctx, (int64_t)(uintptr_t)h));
  JS_SetPropertyStr(ctx, obj, "record", JS_NewCFunction(ctx, hist_record, "record", 1));
  JS_SetPropertyStr(ctx, obj, "reset", JS_NewCFunction(ctx, hist_reset, "reset", 0));
  JS_SetPropertyStr(ctx, obj, "count", JS_NewCFunction(ctx, hist_count, "count", 0));
  JS_SetPropertyStr(ctx, obj, "min", JS_NewCFunction(ctx, hist_min, "min", 0));
  JS_SetPropertyStr(ctx, obj, "max", JS_NewCFunction(ctx, hist_max, "max", 0));
  JS_SetPropertyStr(ctx, obj, "mean", JS_NewCFunction(ctx, hist_mean, "mean", 0));
  JS_SetPropertyStr(ctx, obj, "percentile", JS_NewCFunction(ctx, hist_percentile, "percentile", 2));
  JS_SetPropertyStr(ctx, obj, "exceeds", JS_NewCFunction(ctx, hist_exceeds, "exceeds", 1));
  return obj;
}

/* ============ eventLoopUtilization ============ */
typedef struct { double idle, active; uint64_t hrtime_ms; } ELU;
static JSValue elu_obj(JSContext* ctx, ELU* e) {
  JSValue o = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, o, "idle", JS_NewFloat64(ctx, e->idle));
  JS_SetPropertyStr(ctx, o, "active", JS_NewFloat64(ctx, e->active));
  JS_SetPropertyStr(ctx, o, "utilization",
    JS_NewFloat64(ctx, (e->idle + e->active) > 0 ? e->active / (e->idle + e->active) : 0));
  return o;
}
static JSValue event_loop_utilization(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (!rt || !rt->uv_loop) {
    ELU z = {0,0,0}; return elu_obj(ctx, &z);
  }
  /* Enable idle-time metrics (idempotent) and read cumulative idle time. */
  static bool metrics_enabled = false;
  static uint64_t base_idle_ns = 0;
  static uint64_t base_now_ns = 0;
  if (!metrics_enabled) {
    uv_loop_configure(rt->uv_loop, UV_METRICS_IDLE_TIME);
    metrics_enabled = true;
    base_idle_ns = uv_metrics_idle_time(rt->uv_loop);
    base_now_ns = uv_hrtime();
  }
  uint64_t idle_ns = uv_metrics_idle_time(rt->uv_loop) - base_idle_ns;
  uint64_t now_ns = uv_hrtime() - base_now_ns;
  double idle_ms = idle_ns / 1e6;
  double total_ms = now_ns / 1e6;

  /* If two prior measurements are supplied, return the delta like Node does. */
  if (argc >= 2 && JS_IsObject(argv[0]) && JS_IsObject(argv[1])) {
    double p0_idle=0,p0_active=0,p1_idle=0,p1_active=0;
    JSValue v;
    v=JS_GetPropertyStr(ctx,argv[0],"idle"); JS_ToFloat64(ctx,&p0_idle,v); JS_FreeValue(ctx,v);
    v=JS_GetPropertyStr(ctx,argv[0],"active"); JS_ToFloat64(ctx,&p0_active,v); JS_FreeValue(ctx,v);
    v=JS_GetPropertyStr(ctx,argv[1],"idle"); JS_ToFloat64(ctx,&p1_idle,v); JS_FreeValue(ctx,v);
    v=JS_GetPropertyStr(ctx,argv[1],"active"); JS_ToFloat64(ctx,&p1_active,v); JS_FreeValue(ctx,v);
    ELU d = {p1_idle-p0_idle, p1_active-p0_active, 0};
    if (d.idle<0) d.idle=0;
    if (d.active<0) d.active=0;
    return elu_obj(ctx, &d);
  }
  double active_ms = total_ms > idle_ms ? total_ms - idle_ms : 0;
  ELU e = {idle_ms, active_ms, 0};
  return elu_obj(ctx, &e);
}

/* ============ monitorEventLoopDelay ============ */
typedef struct {
  uv_timer_t timer;
  Histogram hist;
  uint64_t last_ns;
  bool enabled;
} ELDD;
static void eldd_timer_cb(uv_timer_t* t) {
  ELDD* d = (ELDD*)t->data;
  if (!d) return;
  uint64_t now = uv_hrtime();
  if (d->last_ns) {
    uint64_t delay_ns = now - d->last_ns - (uint64_t)d->timer.repeat * 1000000ULL;
    uint64_t delay_ms = delay_ns > 0 ? delay_ns / 1000000ULL : 0;
    d->hist.count++; d->hist.sum += (double)delay_ms;
    if (delay_ms < d->hist.min) d->hist.min = delay_ms;
    if (delay_ms > d->hist.max) d->hist.max = delay_ms;
    unsigned idx=0; uint64_t x=delay_ms; while(x>>=1) idx++; if(idx>=64) idx=63;
    d->hist.buckets[idx]++;
  }
  d->last_ns = now;
}
static JSValue eldd_enable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc;(void)argv;
  JSValue v=JS_GetPropertyStr(ctx,this_val,"_eldd"); int64_t p=0; JS_ToInt64(ctx,&p,v); JS_FreeValue(ctx,v);
  ELDD* d=(ELDD*)(uintptr_t)p;
  if (d && !d->enabled) { uv_timer_start(&d->timer, eldd_timer_cb, 1, 1); d->enabled=true; d->last_ns=uv_hrtime(); }
  return JS_UNDEFINED;
}
static JSValue eldd_disable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc;(void)argv;
  JSValue v=JS_GetPropertyStr(ctx,this_val,"_eldd"); int64_t p=0; JS_ToInt64(ctx,&p,v); JS_FreeValue(ctx,v);
  ELDD* d=(ELDD*)(uintptr_t)p;
  if (d && d->enabled) { uv_timer_stop(&d->timer); d->enabled=false; }
  return JS_UNDEFINED;
}
static JSValue eldd_reset(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc;(void)argv;
  JSValue v=JS_GetPropertyStr(ctx,this_val,"_eldd"); int64_t p=0; JS_ToInt64(ctx,&p,v); JS_FreeValue(ctx,v);
  ELDD* d=(ELDD*)(uintptr_t)p;
  if (d) memset(&d->hist,0,sizeof(d->hist)), d->hist.min=UINT64_MAX;
  return JS_UNDEFINED;
}
static JSValue eldd_get_hist(JSContext* ctx, JSValueConst this_val) {
  JSValue v=JS_GetPropertyStr(ctx,this_val,"_eldd"); int64_t p=0; JS_ToInt64(ctx,&p,v); JS_FreeValue(ctx,v);
  ELDD* d=(ELDD*)(uintptr_t)p;
  Histogram* h=d?&d->hist:NULL;
  JSValue obj=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,obj,"count",JS_NewInt64(ctx,h?(int64_t)h->count:0));
  JS_SetPropertyStr(ctx,obj,"min",JS_NewInt64(ctx,(h&&h->count)?(int64_t)h->min:0));
  JS_SetPropertyStr(ctx,obj,"max",JS_NewInt64(ctx,h?(int64_t)h->max:0));
  JS_SetPropertyStr(ctx,obj,"mean",JS_NewFloat64(ctx,(h&&h->count)?(h->sum/(double)h->count):0));
  return obj;
}
static JSValue eldd_mean(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv){(void)argc;(void)argv;JSValue o=eldd_get_hist(ctx,this_val);JSValue v=JS_GetPropertyStr(ctx,o,"mean");JS_FreeValue(ctx,o);return v;}
static JSValue eldd_min(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv){(void)argc;(void)argv;JSValue o=eldd_get_hist(ctx,this_val);JSValue v=JS_GetPropertyStr(ctx,o,"min");JS_FreeValue(ctx,o);return v;}
static JSValue eldd_max(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv){(void)argc;(void)argv;JSValue o=eldd_get_hist(ctx,this_val);JSValue v=JS_GetPropertyStr(ctx,o,"max");JS_FreeValue(ctx,o);return v;}
static JSValue eldd_percentile(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv){
  JSValue v=JS_GetPropertyStr(ctx,this_val,"_eldd"); int64_t p=0; JS_ToInt64(ctx,&p,v); JS_FreeValue(ctx,v);
  ELDD* d=(ELDD*)(uintptr_t)p; double pp=50; if(argc>0)JS_ToFloat64(ctx,&pp,argv[0]);
  if(!d||d->hist.count==0) return JS_NewInt64(ctx,0);
  uint64_t target=(uint64_t)ceil((pp/100.0)*(double)d->hist.count); if(target==0)target=1;
  uint64_t acc=0; for(unsigned i=0;i<64;i++){acc+=d->hist.buckets[i];if(acc>=target)return JS_NewInt64(ctx,(int64_t)((uint64_t)1<<i));}
  return JS_NewInt64(ctx,(int64_t)d->hist.max);
}
static JSValue monitor_event_loop_delay(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  JSRT_Runtime* rt=(JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if(!rt||!rt->uv_loop) return JS_ThrowTypeError(ctx,"event loop unavailable");
  int resolution=1;
  if(argc>0&&JS_IsObject(argv[0])){JSValue r=JS_GetPropertyStr(ctx,argv[0],"resolution");if(!JS_IsUndefined(r))JS_ToInt32(ctx,&resolution,r);JS_FreeValue(ctx,r);}
  if(resolution<1)resolution=1;
  ELDD* d=(ELDD*)calloc(1,sizeof(ELDD));
  if(!d)return JS_ThrowOutOfMemory(ctx);
  memset(&d->hist,0,sizeof(d->hist)); d->hist.min=UINT64_MAX;
  uv_timer_init(rt->uv_loop,&d->timer); d->timer.data=d; d->timer.repeat=(uint64_t)resolution;
  JSValue obj=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,obj,"_eldd",JS_NewInt64(ctx,(int64_t)(uintptr_t)d));
  JS_SetPropertyStr(ctx,obj,"enable",JS_NewCFunction(ctx,eldd_enable,"enable",0));
  JS_SetPropertyStr(ctx,obj,"disable",JS_NewCFunction(ctx,eldd_disable,"disable",0));
  JS_SetPropertyStr(ctx,obj,"reset",JS_NewCFunction(ctx,eldd_reset,"reset",0));
  JS_SetPropertyStr(ctx,obj,"mean",JS_NewCFunction(ctx,eldd_mean,"mean",0));
  JS_SetPropertyStr(ctx,obj,"min",JS_NewCFunction(ctx,eldd_min,"min",0));
  JS_SetPropertyStr(ctx,obj,"max",JS_NewCFunction(ctx,eldd_max,"max",0));
  JS_SetPropertyStr(ctx,obj,"percentile",JS_NewCFunction(ctx,eldd_percentile,"percentile",2));
  return obj;
}

/* Performance constructor: new Performance() yields an object exposing the
 * same clock (now/timeOrigin). Instances are lightweight views over the
 * process-wide monotonic clock, matching the practical Node semantics. */
static JSValue performance_ctor(JSContext* ctx, JSValueConst new_target,
                                int argc, JSValueConst* argv) {
  (void)new_target; (void)argc; (void)argv;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue perf = JS_GetPropertyStr(ctx, global, "performance");
  JSValue now_fn = JS_GetPropertyStr(ctx, perf, "now");
  JSValue origin = JS_GetPropertyStr(ctx, perf, "timeOrigin");
  JSValue obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "now", now_fn);
  JS_SetPropertyStr(ctx, obj, "timeOrigin", origin);
  JS_FreeValue(ctx, perf); JS_FreeValue(ctx, global);
  return obj;
}

/* Register these APIs onto a perf_hooks module object. */
void JSRT_InitPerfHooksExt(JSContext* ctx, JSValue module) {
  JS_SetPropertyStr(ctx, module, "createHistogram", JS_NewCFunction(ctx, create_histogram, "createHistogram", 0));
  JS_SetPropertyStr(ctx, module, "eventLoopUtilization", JS_NewCFunction(ctx, event_loop_utilization, "eventLoopUtilization", 2));
  JS_SetPropertyStr(ctx, module, "monitorEventLoopDelay", JS_NewCFunction(ctx, monitor_event_loop_delay, "monitorEventLoopDelay", 1));
  /* Performance class (constructor). */
  JS_SetPropertyStr(ctx, module, "Performance",
    JS_NewCFunction2(ctx, performance_ctor, "Performance", 0, JS_CFUNC_constructor, 0));
}
