/*
 * 多线程 JIT 基线测试。
 * 每个线程各自创建/使用/销毁 JSRuntime + JSContext，不跨线程共享。
 * 单线程先跑一次作为参考值，再让 N 个线程并发跑同一段热循环 JS，
 * 比对返回值，并用 per-context 的 compiled 计数确认发生了真实编译。
 *
 * 构建/运行：xmake run whale_thread_test
 */
#include <stdio.h>
#include <string.h>

#include "quickjs.h"
#include "whalejs.h"
#include "cutils.h"

#ifndef TEST_THREADS
#define TEST_THREADS 4
#endif

/* 双层循环 + 300 次调用：确保达到热点阈值并触发 JIT 编译，结果确定。 */
static const char HOT_SRC[] =
    "function hot(n) {"
    "  var s = 0;"
    "  for (var i = 0; i < n; i++) {"
    "    for (var j = 0; j < 10; j++) s += (i ^ j) & 7;"
    "  }"
    "  return s;"
    "}"
    "var last = 0;"
    "for (var k = 0; k < 300; k++) last = hot(500);"
    "last";

typedef struct {
    int id;
    int ok;
    int failures;
    int32_t value;
    uint32_t compiled_delta;
} thread_result_t;

#define CHECK_T(r, cond)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL %s:%d: thread %d: %s\n", __FILE__, __LINE__,         \
                   (r)->id, #cond);                                           \
            (r)->failures++;                                                  \
        }                                                                     \
    } while (0)

static js_mutex_t gate_mu;
static js_cond_t gate_cv;
static int gate_entered;
static int gate_go;

static int expected_compiles(uint32_t count)
{
#ifdef WHALE_JIT_OFF
    return count == 0;
#else
    return count > 0;
#endif
}

static void thread_main(void *arg)
{
    thread_result_t *r = arg;
    JSRuntime *rt;
    JSContext *ctx;
    JSWhaleJitStats st;
    uint32_t compiled_before;
    JSValue v;
    int32_t val = 0;

    /* 所有线程到齐后同时开始，保证 JIT 编译阶段真正重叠。 */
    js_mutex_lock(&gate_mu);
    gate_entered++;
    js_cond_broadcast(&gate_cv);
    while (!gate_go)
        js_cond_wait(&gate_cv, &gate_mu);
    js_mutex_unlock(&gate_mu);

    rt = JS_NewRuntime();
    CHECK_T(r, rt != NULL);
    if (!rt)
        return;

    ctx = JS_NewContext(rt);
    CHECK_T(r, ctx != NULL);
    if (!ctx) {
        JS_FreeRuntime(rt);
        return;
    }

    JS_WhaleSetJitMode(ctx, JS_JIT_LAZY);
    JS_WhaleGetJitStats(ctx, &st);
    compiled_before = st.compiled;

    v = JS_Eval(ctx, HOT_SRC, strlen(HOT_SRC), "<jit-thread>",
                JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);

        printf("FAIL %s:%d: thread %d: JS_Eval exception: %s\n",
               __FILE__, __LINE__, r->id, s ? s : "?");
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        r->failures++;
    } else if (JS_ToInt32(ctx, &val, v) != 0) {
        printf("FAIL %s:%d: thread %d: JS_ToInt32 failed\n",
               __FILE__, __LINE__, r->id);
        r->failures++;
    } else {
        r->value = val;
        r->ok = 1;
    }
    JS_FreeValue(ctx, v);

    JS_WhaleGetJitStats(ctx, &st);
    r->compiled_delta = st.compiled - compiled_before;

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

int main(void)
{
    int failures = 0;
    JSRuntime *rt;
    JSContext *ctx;
    JSWhaleJitStats st;
    uint32_t compiled_before;
    JSValue v;
    int32_t ref = 0;
    int ref_ok = 0;
    js_thread_t threads[TEST_THREADS];
    thread_result_t results[TEST_THREADS];
    int created[TEST_THREADS];
    int created_count = 0;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    /* ---- 单线程参考 ---- */
    rt = JS_NewRuntime();
    if (!rt) {
        printf("whale_thread_test: JS_NewRuntime failed\n");
        return 1;
    }
    ctx = JS_NewContext(rt);
    if (!ctx) {
        printf("whale_thread_test: JS_NewContext failed\n");
        JS_FreeRuntime(rt);
        return 1;
    }

    JS_WhaleGetJitStats(ctx, &st);
    compiled_before = st.compiled;

    v = JS_Eval(ctx, HOT_SRC, strlen(HOT_SRC), "<jit-ref>",
                JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);

        printf("FAIL %s:%d: reference JS_Eval exception: %s\n",
               __FILE__, __LINE__, s ? s : "?");
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        failures++;
    } else if (JS_ToInt32(ctx, &ref, v) != 0) {
        printf("FAIL %s:%d: reference JS_ToInt32 failed\n",
               __FILE__, __LINE__);
        failures++;
    } else if (ref != 17484) {
        /* Comparing only against other JIT threads missed a stale inner-loop
           counter on TinyCC: every thread returned the first row (29). */
        printf("FAIL %s:%d: got %d, expected 17484\n", __FILE__, __LINE__, (int)ref);
        failures++;
    } else {
        ref_ok = 1;
    }
    JS_FreeValue(ctx, v);

    JS_WhaleGetJitStats(ctx, &st);
    if (!expected_compiles(st.compiled - compiled_before)) {
        printf("FAIL %s:%d: reference JIT compiled delta = %u\n",
               __FILE__, __LINE__, st.compiled - compiled_before);
        failures++;
    }
    printf("reference: hot result = %d, compiled delta = %u\n",
           (int)ref, st.compiled - compiled_before);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    /* ---- N 线程并发 ---- */
    js_mutex_init(&gate_mu);
    js_cond_init(&gate_cv);
    for (i = 0; i < TEST_THREADS; i++) {
        memset(&results[i], 0, sizeof(results[i]));
        results[i].id = i + 1;
        created[i] = (js_thread_create(&threads[i], thread_main,
                                       &results[i], 0) == 0);
        if (created[i]) {
            created_count++;
        } else {
            printf("FAIL %s:%d: thread %d: js_thread_create failed\n",
                   __FILE__, __LINE__, i + 1);
            failures++;
        }
    }

    js_mutex_lock(&gate_mu);
    while (gate_entered < created_count)
        js_cond_wait(&gate_cv, &gate_mu);
    gate_go = 1;
    js_cond_broadcast(&gate_cv);
    js_mutex_unlock(&gate_mu);

    for (i = 0; i < TEST_THREADS; i++) {
        thread_result_t *r = &results[i];

        if (!created[i])
            continue;
        if (js_thread_join(threads[i]) != 0) {
            printf("FAIL %s:%d: thread %d: js_thread_join failed\n",
                   __FILE__, __LINE__, r->id);
            failures++;
        }
        failures += r->failures;
        if (r->ok) {
            if (ref_ok && r->value != ref) {
                printf("FAIL %s:%d: thread %d: value %d != reference %d\n",
                       __FILE__, __LINE__, r->id, (int)r->value, (int)ref);
                failures++;
            }
            if (!expected_compiles(r->compiled_delta)) {
                printf("FAIL %s:%d: thread %d: JIT compiled delta = %u\n",
                       __FILE__, __LINE__, r->id, r->compiled_delta);
                failures++;
            }
            printf("thread %d: hot result = %d, compiled delta = %u\n",
                   r->id, (int)r->value, r->compiled_delta);
        }
    }

    js_cond_destroy(&gate_cv);
    js_mutex_destroy(&gate_mu);

    if (failures) {
        printf("whale_thread_test: %d FAILED\n", failures);
        return 1;
    }
    printf("whale_thread_test: ok\n");
    return 0;
}
