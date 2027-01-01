/* The interpreter-only build must have a complete, inert JIT API. */
#include <stdio.h>
#include <string.h>
#include "whalejs.h"

int main(void)
{
    const char source[] =
        "function fib(n) { return n < 2 ? n : fib(n-1) + fib(n-2) } fib(20)";
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    JSWhaleJitStats stats;
    char error[16] = "stale";
    int32_t answer = 0;
    int failed = 0;

    if (!ctx) {
        if (rt)
            JS_FreeRuntime(rt);
        return 1;
    }
    for (int mode = JS_JIT_OFF; mode <= JS_JIT_AOT; ++mode) {
        JS_WhaleSetJitMode(ctx, (JSJitMode)mode);
        JSValue value = JS_Eval(ctx, source, strlen(source), "<fib>", JS_EVAL_TYPE_GLOBAL);
        if (JS_WhaleGetJitMode(ctx) != JS_JIT_OFF || JS_IsException(value) ||
            JS_ToInt32(ctx, &answer, value) < 0 || answer != 6765)
            failed = 1;
        JS_FreeValue(ctx, value);
    }
    JS_WhaleGetJitStats(ctx, &stats);
    if (stats.requests || stats.compiled || stats.failed || JS_WhaleJitReady() ||
        JS_WhaleJitGeneration() || JS_WhaleJitFailureCount() ||
        JS_WhaleGetLastJitFailure(error, sizeof(error)) || *error ||
        JS_WhaleRelocateExtern() || JS_WhaleFindSymbol("missing"))
        failed = 1;
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    printf("whale interpreter test: %s\n", failed ? "FAILED" : "ok");
    return failed;
}
