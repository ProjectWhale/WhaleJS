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

static void reject_simple(JSContext *ctx, const char *src, size_t len, const char *kind)
{
    JSWhaleTSResult ts;
    if (JS_WhaleTSCompileSimple(ctx, src, len, &ts) == 0) {
        fprintf(stderr, "Unexpected simple TS acceptance: %.*s\n", (int)len, src);
        failures++;
    } else {
        CHECK(!ts.js && !ts.hints && !ts.count && !ts.len);
        CHECK(JS_HasException(ctx));
        check_error(ctx, kind);
    }
    JS_WhaleTSFree(ctx, &ts);
}

static void object_tests(JSContext *ctx)
{
    const char *path = "tests/ts/objects.ts";
    JSWhaleTSResult ts;
    if (JS_WhaleTSCompileSimpleFile(ctx, path, &ts) < 0) {
        check_error(ctx, "expected valid objects.ts");
        return;
    }
    signature(&ts, "invoice", 1, (JSWhaleType[]){ JS_WHALE_OBJECT });
    signature(&ts, "total", 1, (JSWhaleType[]){ JS_WHALE_NUMBER });
    int seen = 0;
    for (size_t i = 0; i < ts.local_count; i++) {
        const JSWhaleLocalType *v = &ts.locals[i];
        if (v->owner && !strcmp(v->owner, "invoice") && !strcmp(v->name, "item") &&
            v->type == JS_WHALE_OBJECT) seen |= 1;
        if (v->owner && !strcmp(v->owner, "total") && !strcmp(v->name, "net") &&
            v->type == JS_WHALE_NUMBER) seen |= 2;
        if (!v->owner && !strcmp(v->name, "receipt") && v->type == JS_WHALE_OBJECT) seen |= 4;
    }
    CHECK(seen == 7);
    CHECK(!strstr(ts.js, "interface Charge") && !strstr(ts.js, "implements"));
    JSValue code = JS_Eval(ctx, ts.js, ts.len, path, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(code));
    if (!JS_IsException(code)) {
        CHECK(JS_WhaleApplyTypeHints(ctx, code, ts.hints, ts.count) >= 1);
        JS_WhaleTSFree(ctx, &ts);
        JSValue result = JS_EvalFunction(ctx, code);
        CHECK(!JS_IsException(result));
        JS_FreeValue(ctx, result);
        const char probe[] = "billed === 42 && plain.line.amount === 42 && "
                             "receipt.title === 'sale' && receipt.active && "
                             "receipt.line instanceof Line && details === 'interface: string' && "
                             "compact.row.quantity === 42";
        result = JS_Eval(ctx, probe, sizeof(probe)-1, "<objects>", JS_EVAL_TYPE_GLOBAL);
        CHECK(JS_IsBool(result) && JS_ToBool(ctx, result));
        JS_FreeValue(ctx, result);
    }
    JS_WhaleTSFree(ctx, &ts);
    static const char *bad[] = {
        "interface I { n: number } const x: I = {};",
        "interface I { n: number } const x: I = {n: 'x'};",
        "interface I { n: number } const x: I = {n: 1, typo: true};",
        "function f(x: { n: number }) { return x.n } f({ n: false });",
        "function f(): { n: number } { return { n: false } }",
        "const x = { point: { n: 1 } }; x.point.n = 'x';",
        "const x = { n: 1 }; x.unknown;",
        "const console = 1; console.log(2);",
        "interface I { n: number } class X implements I { n = false }",
        "interface I { f(n: string): number } class X implements I { f(n: number) { return n } }",
        "class X { n: number; constructor(n: string) { this.n = n } }",
        "class X { n: number; }",
        "class X { n: number; constructor() { this.n = this.n } }",
        "class X { n: number; constructor() { this.n = 1 } next = this.n; }",
        "class X { f(): void {} } const n = new X().f();",
        "class X { constructor(n: number) {} } new X('no');",
        "class X { f(n: number) { return n } } new X().f(true);",
        "class X { n = 1; f() { this.n = 'bad'; return 0 } }",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        reject_simple(ctx, bad[i], strlen(bad[i]), "TypeError");
}

static void control_flow_tests(JSContext *ctx)
{
    JSWhaleTSResult ts;
    const char *entry = "tests/ts/control-flow.ts";
    if (JS_WhaleTSCompileSimpleFile(ctx, entry, &ts) < 0) {
        check_error(ctx, "expected valid control-flow.ts");
        return;
    }
    CHECK(ts.implicit_any_count == 4);
    signature(&ts, "fib", 1, (JSWhaleType[]){ JS_WHALE_NUMBER });
    signature(&ts, "apply", 1, (JSWhaleType[]){ JS_WHALE_NUMBER });
    signature(&ts, "unpack", 1, (JSWhaleType[]){ JS_WHALE_OBJECT });
    signature(&ts, "plainAdd", 2, (JSWhaleType[]){ JS_WHALE_UNKNOWN, JS_WHALE_UNKNOWN });
    CHECK(strstr(ts.js, "/name: number/") && strstr(ts.js, "`x: string "));
    JSValue code = JS_WhaleTSCompileBytecode(ctx, &ts, entry, JS_EVAL_TYPE_GLOBAL);
    JS_WhaleTSFree(ctx, &ts);
    CHECK(!ts.implicit_any_count);
    if (JS_IsException(code)) {
        check_error(ctx, "expected valid bytecode");
        return;
    }
    JSValue result = JS_EvalFunction(ctx, code);
    if (JS_IsException(result))
        check_error(ctx, "expected control-flow execution");
    JS_FreeValue(ctx, result);
    result = JS_Eval(ctx, "flowResult", 10, "<flow>", JS_EVAL_TYPE_GLOBAL);
    CHECK(JS_IsBool(result) && JS_ToBool(ctx, result));
    JS_FreeValue(ctx, result);

    const char issue[] = "function fib(n: number) {\n  if (n < 2) return 1;\n"
                         "  return fib(n-1) + fib(n-2)\n}\n\nconsole.log(fib(40))";
    code = JS_WhaleTSParseSimple(ctx, issue, sizeof(issue)-1, "fib.ts");
    CHECK(!JS_IsException(code)); /* compile-only, no console on this context */
    JS_FreeValue(ctx, code);
    const char plain[] = "function add(n) { n+1 }";
    CHECK(JS_WhaleTSCompileSimple(ctx, plain, sizeof(plain)-1, &ts) == 0);
    CHECK(ts.implicit_any_count == 1);
    JS_WhaleTSFree(ctx, &ts);
    const char untyped[] =
        "function discard(n) { n+1 }"
        "function first() { return arguments[0] }"
        "const discarded = discard(1); const actual = first(42);"
        "discarded === undefined && actual === 42;";
    code = JS_WhaleTSParseSimple(ctx, untyped, sizeof(untyped)-1, "untyped.ts");
    CHECK(!JS_IsException(code));
    if (!JS_IsException(code)) {
        result = JS_EvalFunction(ctx, code);
        CHECK(JS_IsBool(result) && JS_ToBool(ctx, result));
        JS_FreeValue(ctx, result);
    }
    /* The source API must not try to resolve the host's module graph. */
    const char module[] = "import { external } from './unavailable.mjs';"
                          "export function run(n: number) { return external(n) }";
    CHECK(JS_WhaleTSCompileSimple(ctx, module, sizeof(module)-1, &ts) == 0);
    CHECK(ts.js && strstr(ts.js, "./unavailable.mjs") && !strstr(ts.js, ": number"));
    JS_WhaleTSFree(ctx, &ts);
    const char asi[] = "function asi(n: number) { return /*\xe2\x80\xa8*/ n }"
                       "const call = 1\n(2);";
    CHECK(JS_WhaleTSCompileSimple(ctx, asi, sizeof(asi)-1, &ts) == 0);
    JS_WhaleTSFree(ctx, &ts);
    const char script[] =
        "function hostWrap(eval) { return eval('ok') }"
        "class Base { constructor(x) { this.x = x; } }"
        "class Sub extends Base { get size() { return this.x.length } }"
        "const dynamic = {}; dynamic.run = s => new Sub(s).size;"
        "const copy = { ...dynamic, __proto__: {} };"
        "const label = 'ok'; copy.run(hostWrap(x => x)) === label.length";
    code = JS_WhaleTSParseSimple(ctx, script, sizeof(script)-1, "script.ts");
    if (JS_IsException(code)) {
        check_error(ctx, "expected valid JS");
    } else {
        result = JS_EvalFunction(ctx, code);
        CHECK(JS_IsBool(result) && JS_ToBool(ctx, result));
        JS_FreeValue(ctx, result);
    }
    /* TS parsing must never leak into the host's normal JS entry point. */
    CHECK(JS_IsException(JS_Eval(ctx, issue, sizeof(issue)-1, "fib.js",
                                 JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY)));
    check_error(ctx, "SyntaxError");
}

static void simple_tests(JSContext *ctx)
{
    JSWhaleTSResult ts;
    const char *entry = "tests/ts/simple.ts";
    if (JS_WhaleTSCompileSimpleFile(ctx, entry, &ts) < 0) {
        check_error(ctx, "expected valid simple.ts");
        return;
    }
    CHECK(ts.count == 3);
    signature(&ts, "simpleSquare", 1, (JSWhaleType[]){ JS_WHALE_NUMBER });
    signature(&ts, "simpleFee", 2, (JSWhaleType[]){ JS_WHALE_NUMBER, JS_WHALE_BOOLEAN });
    signature(&ts, "simpleLabel", 2, (JSWhaleType[]){ JS_WHALE_STRING, JS_WHALE_BIGINT });
    JSValue code = JS_Eval(ctx, ts.js, ts.len, entry,
                           JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(code));
    if (!JS_IsException(code)) {
        CHECK(JS_WhaleApplyTypeHints(ctx, code, ts.hints, ts.count) == 3);
        JS_WhaleTSFree(ctx, &ts);
        JSValue result = JS_EvalFunction(ctx, code);
        CHECK(!JS_IsException(result));
        JS_FreeValue(ctx, result);
        warmup(ctx, "simpleSquare", 0);
        const char probe[] = "simpleValue === 81 && simpleText === 'kind: number /* literal */ 5'";
        result = JS_Eval(ctx, probe, sizeof(probe)-1, "<simple>", JS_EVAL_TYPE_GLOBAL);
        CHECK(JS_IsBool(result) && JS_ToBool(ctx, result));
        JS_FreeValue(ctx, result);
    }
    JS_WhaleTSFree(ctx, &ts);

    const char bytes[] = "function fib(n: number): number {"
                         "return n < 2 ? n : fib(n-1) + fib(n-2) }"
                         "console.log(fib(8));x";
    /* Do not read the sentinel x after the input. No console is installed
       on this context, so evaluating the script here would throw. */
    CHECK(JS_WhaleTSCompileSimple(ctx, bytes, sizeof(bytes)-2, &ts) == 0);
    CHECK(ts.count == 1 && ts.js && !strstr(ts.js, ": number"));
    JS_WhaleTSFree(ctx, &ts);

    const char assign[] = "let a = 1 \ntype N = /*\xe2\x80\xa9*/ number\n+2;"
                          "function triple(x: N) { let y = x; x = x + x; y = x + y; return y }"
                          "a = triple(a); a";
    CHECK(JS_WhaleTSCompileSimple(ctx, assign, sizeof(assign)-1, &ts) == 0);
    if (ts.js) {
        CHECK(strstr(ts.js, "\xe2\x80\xa9") != NULL);
        JSValue result = JS_Eval(ctx, ts.js, ts.len, "<assign>", JS_EVAL_TYPE_GLOBAL);
        int32_t n;
        CHECK(JS_IsNumber(result) && JS_ToInt32(ctx, &n, result) == 0 && n == 3);
        JS_FreeValue(ctx, result);
    }
    JS_WhaleTSFree(ctx, &ts);

    static const char *conflicts[] = {
        "let a: number = 'x';",
        "const n = 4; const bad: boolean = n + 2;",
        "function f(n: number): string { return n * 2 }",
        "function f(n: number) { return n } f(false);",
        "function f(n: number) { return n } f();",
        "function f(n: bigint) { return n * 2 }",
        "function f(n: number) { return n + 2 } const s: string = f(1);",
        "let n = 0; n = true;",
        "const fixed = 1; fixed = 2;",
        "function f(n: number) { n = 'bad'; return n }",
        "function f(x: number): number { if (x > 1) return 'bad'; return x }",
        "for (let i: number = 0; i < 2; i++) { const x: boolean = i; }",
        "function f(n: number) { if (n < 2) return 1; return f('x'); }",
        "// comment\xe2\x80\xa8" "let n: number = false;",
        "// comment\xe2\x80\xa9" "let n: number = false;",
    };
    static const char *unsupported[] = {
        "function f<T>(x: T) { return x }",
        "function f(x: Missing) { if (x) return x }",
        "function f(eval: number) { return eval }",
        "const x = (n: number): number => ;",
        "function f(x: number) { if (x) return x; else }",
        "interface I { value?: number }",
        "interface I { value: number; value: string }",
        "class A { constructor(public x: number) {} }",
        "enum X { Y }",
        "type A = string | number;",
        "function bad(x: number) { return x } /* unclosed",
        "let y = 'unclosed",
        "type number = string;",
        "type switch = number;",
        "type\nFoo = number;",
        "const s = 1; const s = 2;",
    };
    for (size_t i = 0; i < sizeof(conflicts) / sizeof(*conflicts); i++)
        reject_simple(ctx, conflicts[i], strlen(conflicts[i]), "TypeError");
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(*unsupported); i++)
        reject_simple(ctx, unsupported[i], strlen(unsupported[i]), "SyntaxError");
    const char nul[] = "let a = 1;\0a";
    reject_simple(ctx, nul, sizeof(nul)-1, "TypeError");
    char nested[160];
    memset(nested, '(', sizeof(nested));
    reject_simple(ctx, nested, sizeof(nested), "SyntaxError");
    CHECK(JS_WhaleTSCompileSimpleFile(ctx, "tests/ts/no-such-file.ts", &ts) < 0);
    check_error(ctx, "no-such-file.ts");
    CHECK(JS_WhaleTSCompileSimpleFile(ctx, "tests/ts", &ts) < 0);
    check_error(ctx, "Cannot read");
    JS_WhaleTSFree(ctx, &ts);
}

#include "test_local_types.inc"

int main(int argc, char **argv)
{
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    if (!ctx)
        return EXIT_FAILURE;
    read_tests(ctx);
    simple_tests(ctx);
    object_tests(ctx);
    control_flow_tests(ctx);
    local_type_tests(ctx, argc == 1);
    if (argc == 1) {
        compile_tests(ctx);
        module_test(ctx);
    } else {
        CHECK(argc == 2 && !strcmp(argv[1], "--simple"));
    }
    CHECK(!JS_HasException(ctx));
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    if (failures)
        return EXIT_FAILURE;
    puts("TypeScript frontend: ok");
    return 0;
}
