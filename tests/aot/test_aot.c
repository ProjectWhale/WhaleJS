#include "whale_aot.h"
#include "whale_jit.h"
#include <stdio.h>
#include <stdlib.h>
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
    /* Index zero belongs to the entry script. JS_JIT_OFF must not disable
       trusted functions compiled offline. A failed table validation must
       not attach the first record. */
    JSWhaleAOTEntry entry = {1, 2, test_native, NULL, 0};
    JSWhaleAOTEntry invalid[] = {entry, {2, 0, test_native, NULL, 0}};
    JSWhaleAOTStats stats;
    JSValue result;
    FILE *c = tmpfile(), *h = tmpfile();
    int n;
    CHECK(!JS_IsException(code) && c && h);
    /* A metadata-only unit cannot be dispatched by the interpreter, even
       if a caller passes a partial native table or omits binding entirely. */
    size_t size;
    uint8_t *metadata = JS_WriteObject(ctx, &size, code,
                                       JS_WRITE_OBJ_BYTECODE | JS_WHALE_NATIVE_METADATA);
    CHECK(metadata && size && (metadata[0] & 128));
    result = JS_ReadObject(ctx, metadata, size, JS_READ_OBJ_BYTECODE);
    CHECK(JS_IsException(result));
    JS_FreeValue(ctx, JS_GetException(ctx));
    result = JS_ReadObject(ctx, metadata, size, JS_READ_OBJ_BYTECODE | JS_WHALE_NATIVE_METADATA);
    js_free(ctx, metadata);
    CHECK(!JS_IsException(result));
    CHECK(JS_WhaleAOTBind(ctx, result, &entry, 1) == -1);
    JS_FreeValue(ctx, JS_GetException(ctx));
    CHECK(JS_IsException(JS_EvalFunction(ctx, result)));
    JS_FreeValue(ctx, JS_GetException(ctx));
    CHECK(!calls);
    CHECK(JS_WhaleApplyTypeHints(ctx, code, duplicates, 2) == 0);
    CHECK(JS_WhaleApplyTypeHints(ctx, code, &hint, 1) == 1);
    n = JS_WhaleAOTEmitProgram(ctx, &code, 1, c, h, &stats);
    CHECK(n == (JS_WhaleGetJitMode(ctx) == JS_JIT_OFF ? 0 : 1));
    CHECK(stats.units == 1 && stats.conservative == 2 && !stats.interpreted);
    CHECK(ftell(c) > 0 && ftell(h) > 0);
    char *body, *header;
    CHECK(JS_WhaleAOTEmitBuffer(ctx, &code, 1, &body, &header, NULL) == n);
    CHECK(strlen(body) == (size_t)ftell(c) && strlen(header) == (size_t)ftell(h));
    CHECK(strstr(body, "whale_safe_") && strstr(header, "whale_program"));
    unsigned char *image = (unsigned char *)body;
    CHECK(JS_WhaleAOTBuild(body, "unknown", &image, &size) < 0 && !image && !size);
    const char *targets[] = {"x86_64", "arm64", "i386-pe"};
    const int machines[] = {62, 183, 3};
    for (unsigned i = 0; i < 3; i++) {
        CHECK(!JS_WhaleAOTBuild(body, targets[i], &image, &size));
        CHECK(size > 64 && !memcmp(image, "\177ELF", 4) && image[16] == 1);
        CHECK(image[18] == machines[i] && !image[19]);
        free(image);
    }
#ifdef WHALE_BUNDLED
    for (int i = 0; i < 2; i++) {
        CHECK(!JS_WhaleAOTBuild(body, NULL, &image, &size));
        CHECK(size > 1024 && (!memcmp(image, "MZ", 2) || !memcmp(image, "\177ELF", 4)));
        free(image);
    }
#else
    CHECK(JS_WhaleAOTBuild(body, NULL, &image, &size) < 0 && !image && !size);
#endif
    free(body);
    free(header);
    fclose(c);
    fclose(h);
    CHECK(JS_WhaleAOTBind(ctx, code, invalid, 2) == -1);
    JS_FreeValue(ctx, JS_GetException(ctx));
    JS_WhaleSetJitMode(ctx, JS_JIT_OFF);
    result = JS_EvalFunction(ctx, JS_DupValue(ctx, code));
    CHECK(!JS_IsException(result) && !calls);
    JS_FreeValue(ctx, result);
    CHECK(JS_WhaleAOTBind(ctx, code, &entry, 1) == 1);
    CHECK(!calls);
    result = JS_EvalFunction(ctx, code);
    CHECK(!JS_IsException(result));
    CHECK(calls == 1);
    JS_FreeValue(ctx, result);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    puts("AOT guards: ok");
    return 0;
}
