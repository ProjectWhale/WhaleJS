/* Included by test_ts.c. The compiled result must own its metadata, even
   when the source artifact and the top-level frame have been released. */
static void check_local(JSContext *ctx, JSValueConst code, const char *owner,
                        const char *name, JSWhaleType type, int require_slot)
{
    const JSWhaleLocalInfo *locals = NULL;
    int count = JS_WhaleGetLocalTypes(ctx, code, owner, &locals);
    JSAtom atom = JS_NewAtom(ctx, name);
    int found = 0;
    CHECK(count >= 0 && (!count || locals));
    for (int i = 0; i < count; ++i) {
        if (locals[i].name == atom) {
            CHECK(locals[i].type == type);
            CHECK(!require_slot || locals[i].slot >= 0);
            found++;
        }
    }
    JS_FreeAtom(ctx, atom);
    if (found != (type != JS_WHALE_UNKNOWN))
        fprintf(stderr, "%s.%s: matched %d of %d local types\n",
                owner ? owner : "<root>", name, found, count);
    CHECK(found == (type != JS_WHALE_UNKNOWN));
}

static void local_type_tests(JSContext *ctx, int external)
{
    const char input[] =
        "function localExample(x: number): number { "
        "const price = x * 2; let fee: number = 2; "
        "const valid = price > 0; return valid ? price + fee : 0 } "
        "var localTotal = localExample(20);";
    JSValue code = JS_WhaleTSParseSimple(ctx, input, sizeof(input)-1, "local.ts");
    CHECK(!JS_IsException(code));
    if (JS_IsException(code)) {
        check_error(ctx, NULL);
        return;
    }
    check_local(ctx, code, NULL, "localTotal", JS_WHALE_NUMBER, 0);
    check_local(ctx, code, "localExample", "price", JS_WHALE_NUMBER, 1);
    check_local(ctx, code, "localExample", "fee", JS_WHALE_NUMBER, 1);
    check_local(ctx, code, "localExample", "valid", JS_WHALE_BOOLEAN, 1);
    check_local(ctx, code, "missing", "valid", JS_WHALE_UNKNOWN, 0);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue before = JS_GetPropertyStr(ctx, global, "localTotal");
    CHECK(JS_IsUndefined(before));
    JS_FreeValue(ctx, before);
    JSValue result = JS_EvalFunction(ctx, code);
    CHECK(!JS_IsException(result));
    JS_FreeValue(ctx, result);
    JSValue total = JS_GetPropertyStr(ctx, global, "localTotal");
    int32_t n;
    CHECK(JS_ToInt32(ctx, &n, total) == 0 && n == 42);
    JS_FreeValue(ctx, total);
    JSValue fn = JS_GetPropertyStr(ctx, global, "localExample");
    check_local(ctx, fn, NULL, "price", JS_WHALE_NUMBER, 1);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, global);

    const char invalid[] = "const x: number = false;";
    CHECK(JS_IsException(JS_WhaleTSParseSimple(ctx, invalid, sizeof(invalid)-1, "bad.ts")));
    check_error(ctx, "TypeError");

    JSWhaleTSResult ts;
    const char json[] = "{\"version\":1,\"hints\":[],"
        "\"js\":\"function nested(){let a=1;{let a=2;}const b='s';return a+b;} "
        "function f(){function same(){let x=1}} function g(){function same(){let x='s'}}\","
        "\"locals\":[{\"owner\":\"nested\",\"name\":\"a\",\"type\":\"number\"},"
        "{\"owner\":\"nested\",\"name\":\"b\",\"type\":\"string\"},"
        "{\"owner\":\"same\",\"name\":\"x\",\"type\":\"number\"}]}";
    CHECK(JS_WhaleTSRead(ctx, json, sizeof(json)-1, &ts) == 0);
    CHECK(ts.local_count == 3);
    code = JS_WhaleTSCompileBytecode(ctx, &ts, "nested.ts", JS_EVAL_TYPE_GLOBAL);
    JS_WhaleTSFree(ctx, &ts);
    CHECK(!JS_IsException(code));
    check_local(ctx, code, "nested", "a", JS_WHALE_UNKNOWN, 0);
    check_local(ctx, code, "nested", "b", JS_WHALE_STRING, 1);
    check_local(ctx, code, "same", "x", JS_WHALE_UNKNOWN, 0);
    JS_FreeValue(ctx, code);

    static const char *bad_rows[] = {
        "null", "{}", "[null]", "[{\"name\":\"x\",\"type\":\"number\"}]",
        "[{\"owner\":null,\"name\":\"\",\"type\":\"number\"}]",
        "[{\"owner\":null,\"name\":\"x\",\"type\":\"wrong\"}]",
        "[{\"owner\":\"fn\",\"name\":\"x\",\"type\":\"object\"},"
        "{\"owner\":\"f\\u0000n\",\"name\":\"x\",\"type\":\"number\"}]"
    };
    for (size_t i = 0; i < sizeof(bad_rows)/sizeof(*bad_rows); i++) {
        char doc[256];
        int len = snprintf(doc, sizeof(doc),
            "{\"version\":1,\"js\":\"\",\"hints\":[],\"locals\":%s}", bad_rows[i]);
        CHECK(len > 0 && (size_t)len < sizeof(doc));
        CHECK(JS_WhaleTSRead(ctx, doc, len, &ts) < 0);
        CHECK(!ts.local_count && !ts.locals && !ts.js);
        check_error(ctx, "TypeError");
        JS_WhaleTSFree(ctx, &ts);
    }
    if (external && compile_file(ctx, "tests/ts/module.ts", &ts)) {
        code = JS_WhaleTSCompileBytecode(ctx, &ts, "module.ts", JS_EVAL_TYPE_MODULE);
        JS_WhaleTSFree(ctx, &ts);
        CHECK(!JS_IsException(code));
        check_local(ctx, code, NULL, "invoice", JS_WHALE_NUMBER, 0);
        JS_FreeValue(ctx, code);
    }
    if (external && compile_file(ctx, "tests/ts/locals.ts", &ts)) {
        code = JS_WhaleTSCompileBytecode(ctx, &ts, "locals.ts", JS_EVAL_TYPE_GLOBAL);
        JS_WhaleTSFree(ctx, &ts);
        CHECK(!JS_IsException(code));
        check_local(ctx, code, NULL, "line", JS_WHALE_OBJECT, 0);
        check_local(ctx, code, "subtotal", "line", JS_WHALE_NUMBER, 1);
        check_local(ctx, code, "subtotal", "paid", JS_WHALE_BOOLEAN, 1);
        check_local(ctx, code, "render", "formatted", JS_WHALE_STRING, 1);
        check_local(ctx, code, "nested", "active", JS_WHALE_STRING, 1);
        check_local(ctx, code, "outer", "active", JS_WHALE_BOOLEAN, 1);
        check_local(ctx, code, "fee", "total", JS_WHALE_BIGINT, 1);
        JS_FreeValue(ctx, code);
    }
}
