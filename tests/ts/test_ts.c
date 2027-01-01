#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "whale_ts.h"

static int failures;

#define CHECK(expr) do {                                                     \
    if (!(expr)) {                                                           \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++;                                                          \
    }                                                                        \
} while (0)

static void check_error(JSContext *ctx, const char *part)
{
    JSValue err = JS_GetException(ctx);
    const char *s = JS_ToCString(ctx, err);
    if (part && (!s || !strstr(s, part))) {
        fprintf(stderr, "Expected '%s', got '%s'\n", part, s ? s : "(null)");
        failures++;
    }
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, err);
}

static int compile_file(JSContext *ctx, const char *path, JSWhaleTSResult *ts)
{
    if (JS_WhaleTSCompileFile(ctx, path, NULL, ts) == 0)
        return 1;
    JSValue err = JS_GetException(ctx);
    const char *s = JS_ToCString(ctx, err);
    fprintf(stderr, "%s: %s\n", path, s ? s : "compilation failed");
    failures++;
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, err);
    return 0;
}

static void read_tests(JSContext *ctx)
{
    static const char valid[] =
        "{\"version\":1,\"js\":\"let x = 42;\",\"hints\":["
        "{\"name\":\"f\",\"args\":[\"unknown\",\"string\"]}]}";
    static const char *invalid[] = {
        "{",
        "{\"version\":2,\"js\":\"\",\"hints\":[]}",
        "{\"version\":1,\"js\":null,\"hints\":[]}",
        "{\"version\":1,\"js\":\"x\\u0000y\",\"hints\":[]}",
        "{\"version\":1,\"js\":\"\",\"hints\":{}}",
        "{\"version\":1,\"js\":\"\",\"hints\":[null]}",
        "{\"version\":1,\"js\":\"\",\"hints\":[{\"name\":\"\",\"args\":[]}]}",
        "{\"version\":1,\"js\":\"\",\"hints\":[{\"name\":\"f\",\"args\":3}]}",
        "{\"version\":1,\"js\":\"\",\"hints\":[{\"name\":\"f\",\"args\":[\"boolean\"]},"
        "{\"name\":\"g\",\"args\":[\"number\",\"other\"]}]}",
    };
    JSWhaleTSResult ts;
    char bytes[sizeof(valid) - 1];
    memcpy(bytes, valid, sizeof(bytes)); /* deliberately not NUL terminated */
    CHECK(JS_WhaleTSRead(ctx, bytes, sizeof(bytes), &ts) == 0);
    CHECK(ts.len == 11 && ts.js && !strcmp(ts.js, "let x = 42;"));
    CHECK(ts.count == 1 && ts.hints[0].argc == 2 &&
          !strcmp(ts.hints[0].name, "f") &&
          ts.hints[0].args[0] == JS_WHALE_UNKNOWN &&
          ts.hints[0].args[1] == JS_WHALE_STRING);
    JS_WhaleTSFree(ctx, &ts);
    JS_WhaleTSFree(ctx, &ts);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        CHECK(JS_WhaleTSRead(ctx, invalid[i], strlen(invalid[i]), &ts) < 0);
        CHECK(!ts.js && !ts.hints && !ts.count && !ts.len);
        CHECK(JS_HasException(ctx));
        check_error(ctx, NULL);
        JS_WhaleTSFree(ctx, &ts);
    }
}

static void signature(JSWhaleTSResult *ts, const char *name,
                      int argc, const JSWhaleType *args)
{
    for (size_t i = 0; i < ts->count; i++) {
        const JSWhaleTypeHint *h = &ts->hints[i];
        if (strcmp(name, h->name) != 0)
            continue;
        CHECK(h->argc == argc &&
              !memcmp(h->args, args, sizeof(*args) * argc));
        return;
    }
    fprintf(stderr, "Missing TypeScript hint for %s\n", name);
    failures++;
}

/* Call directly from C so no surrounding JS loop can trigger an unrelated
   eager compilation. One bad observation must cancel speculative warmup. */
static void warmup(JSContext *ctx, const char *name, int mismatch)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue fn = JS_GetPropertyStr(ctx, global, name);
    JSWhaleJitStats before, after;
    JS_WhaleGetJitStats(ctx, &before);
    for (int i = 0; i < WHALE_PROFILE_CALLS; ++i) {
        JSValue arg = mismatch && !i ? JS_NewString(ctx, "3") : JS_NewInt32(ctx, 3);
        JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
        int32_t value;
        CHECK(JS_IsNumber(result) && JS_ToInt32(ctx, &value, result) == 0 && value == 9);
        JS_FreeValue(ctx, result);
        JS_FreeValue(ctx, arg);
    }
    JS_WhaleGetJitStats(ctx, &after);
    if (!getenv("WHALE_JIT_HOT") && !getenv("WHALE_JIT_SKIP")) {
        int expect = !mismatch && JS_WhaleGetJitMode(ctx) != JS_JIT_OFF;
        CHECK(after.compiled == before.compiled + expect);
        CHECK(after.failed == before.failed);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, global);
}

static void compile_tests(JSContext *ctx)
{
    const char *entry = "tests/ts/sample.ts";
    JSWhaleTSResult ts;
    CHECK(JS_WhaleTSCompileFile(ctx, "tests/ts/error & spaces.ts", NULL, &ts) < 0);
    check_error(ctx, "TS2322");
    if (!compile_file(ctx, entry, &ts))
        return;
    CHECK(ts.count == 5);
    signature(&ts, "square", 1, (JSWhaleType[]){ JS_WHALE_NUMBER });
    signature(&ts, "tag", 4, (JSWhaleType[]){
        JS_WHALE_STRING, JS_WHALE_BOOLEAN, JS_WHALE_OBJECT, JS_WHALE_BIGINT });
    signature(&ts, "increment", 2, (JSWhaleType[]){
        JS_WHALE_NUMBER, JS_WHALE_UNKNOWN });
    signature(&ts, "mix", 4, (JSWhaleType[]){
        JS_WHALE_NUMBER, JS_WHALE_UNKNOWN, JS_WHALE_UNKNOWN, JS_WHALE_UNKNOWN });

    JSValue compiled = JS_Eval(ctx, ts.js, ts.len, entry,
                               JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(compiled));
    if (!JS_IsException(compiled)) {
        int matched = JS_WhaleApplyTypeHints(ctx, compiled, ts.hints, ts.count);
        CHECK(matched >= 1);
        JS_WhaleTSFree(ctx, &ts); /* the engine cannot borrow the hint array */
        JSValue result = JS_EvalFunction(ctx, compiled);
        CHECK(!JS_IsException(result));
        JS_FreeValue(ctx, result);

        warmup(ctx, "coldSquare", 1);
        warmup(ctx, "square", 0);
        /* Unchecked callers may violate TS annotations. Guards must hold. */
        const char probe[] = "total === 39 && square('4') === 16 && "
                             "increment(2, 'foo') === '2foo'";
        result = JS_Eval(ctx, probe, sizeof(probe) - 1, "<probe>", JS_EVAL_TYPE_GLOBAL);
        CHECK(JS_IsBool(result) && JS_ToBool(ctx, result) == 1);
        JS_FreeValue(ctx, result);
    }
    JS_WhaleTSFree(ctx, &ts);
}

static void module_test(JSContext *ctx)
{
    const char *path = "tests/ts/module.ts";
    JSWhaleTSResult ts;
    if (!compile_file(ctx, path, &ts))
        return;
    CHECK(ts.count == 1);
    signature(&ts, "subtotal", 1, (JSWhaleType[]){ JS_WHALE_OBJECT });
    JSValue module = JS_Eval(ctx, ts.js, ts.len, path,
                             JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(JS_VALUE_GET_TAG(module) == JS_TAG_MODULE);
    if (JS_VALUE_GET_TAG(module) == JS_TAG_MODULE) {
        CHECK(JS_WhaleApplyTypeHints(ctx, module, ts.hints, ts.count) == 1);
        JSValue result = JS_EvalFunction(ctx, JS_DupValue(ctx, module));
        CHECK(JS_PromiseState(ctx, result) == JS_PROMISE_FULFILLED);
        JS_FreeValue(ctx, result);
        JSValue ns = JS_GetModuleNamespace(ctx, JS_VALUE_GET_PTR(module));
        CHECK(!JS_IsException(ns));
        if (!JS_IsException(ns)) {
            JSValue invoice = JS_GetPropertyStr(ctx, ns, "invoice");
            int32_t value;
            CHECK(JS_IsNumber(invoice) && JS_ToInt32(ctx, &value, invoice) == 0 &&
                  value == 42);
            JS_FreeValue(ctx, invoice);
        }
        JS_FreeValue(ctx, ns);
    }
    JS_FreeValue(ctx, module);
    JS_WhaleTSFree(ctx, &ts);
}

int main(void)
{
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    if (!ctx)
        return EXIT_FAILURE;
    read_tests(ctx);
    compile_tests(ctx);
    module_test(ctx);
    CHECK(!JS_HasException(ctx));
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    if (failures)
        return EXIT_FAILURE;
    puts("TypeScript frontend: ok");
    return 0;
}
