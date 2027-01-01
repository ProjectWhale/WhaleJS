#include "whale_aot.h"
#include <stdio.h>
#include <string.h>

#define CHECK(v) do { if (!(v)) { fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #v); return 1; } } while (0)

static int calls;
static double test_native(double *a, int *deopt)
{
    (void)deopt;
    calls++;
    return a[0] * a[0] + a[1];
}

int main(void)
{
    const char source[] = "function f(x,y){return x*x+y} "
        "if(f(3,2)!==11 || f(3,'x')!=='9x') throw Error('bad guard');";
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = JS_NewContext(rt);
    JSValue code = JS_Eval(ctx, source, sizeof(source)-1, "test.js",
                           JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    JSWhaleType types[] = {JS_WHALE_NUMBER, JS_WHALE_NUMBER};
    JSWhaleTypeHint hint = {"f", 2, types};
    JSWhaleType unknown[] = {JS_WHALE_UNKNOWN, JS_WHALE_UNKNOWN};
    JSWhaleTypeHint duplicates[] = {{"f", 2, unknown}, hint};
    JSWhaleAOTEntry entry = {0, 2, test_native};
    JSValue result;
    FILE *c = tmpfile(), *h = tmpfile();
    int n;
    CHECK(!JS_IsException(code) && c && h);
    CHECK(JS_WhaleApplyTypeHints(ctx, code, duplicates, 2) == 0);
    CHECK(JS_WhaleApplyTypeHints(ctx, code, &hint, 1) == 1);
    n = JS_WhaleAOTEmit(ctx, code, c, h);
    CHECK(n == (JS_WhaleGetJitMode(ctx) == JS_JIT_OFF ? 0 : 1));
    CHECK(ftell(c) > 0 && ftell(h) > 0);
    fclose(c);
    fclose(h);
    CHECK(JS_WhaleAOTBind(ctx, code, &entry, 1) == 1);
    CHECK(!calls);
    result = JS_EvalFunction(ctx, code);
    CHECK(!JS_IsException(result));
    CHECK(calls == (JS_WhaleGetJitMode(ctx) == JS_JIT_OFF ? 0 : 1));
    JS_FreeValue(ctx, result);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    puts("AOT guards: ok");
    return 0;
}
