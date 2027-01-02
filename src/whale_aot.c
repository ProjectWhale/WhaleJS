/* Offline code generation. The host never loads the target image. */
#define JS_WHALE_AOT_EMITTER
#include "whale_aot.h"
#include "whale_jit.h"
#include "whale_native.h"
#include "quickjs-libc.h"
#include <limits.h>
#include <string.h>

static const char *module_name(JSContext *ctx, JSValueConst code)
{
    JSAtom atom = JS_GetModuleName(ctx, JS_VALUE_GET_PTR(code));
    const char *name = JS_AtomToCString(ctx, atom);
    JS_FreeAtom(ctx, atom);
    return name;
}

#ifndef WHALE_AOT_RUNTIME_ONLY
#include "cutils.h"
#define WHALE_AOT_TEXT(decl) #decl "\n"
static const char aot_abi[] = JS_WHALE_AOT_ABI(WHALE_AOT_TEXT);
#undef WHALE_AOT_TEXT
#define WHALE_PROTO(ret, name, args) #ret " " #name #args ";\n"
static const char native_abi[] = WHALE_NATIVE_API(WHALE_PROTO);
#undef WHALE_PROTO

typedef struct {
    unsigned index, self_guard;
    int argc, fast, safe;
} EntrySpec;

typedef struct {
    DynBuf *c;
    EntrySpec *entries;
    unsigned base, index, count, capacity;
    JSWhaleAOTStats stats;
} Emitter;

static int numeric_types(uint32_t types)
{
    for (; types; types >>= 4)
        if ((types & 15) && (types & 15) != JS_WHALE_NUMBER)
            return 0;
    return 1;
}

static int emit_function(void *opaque, JSContext *ctx, const JSWhaleFuncInfo *info,
                         uint32_t types, JSWhaleNumericFn *run,
                         JSWhaleConservativeFn *generic, unsigned *guard)
{
    Emitter *e = opaque;
    unsigned index = e->index++, symbol = e->base + index;
    char *source = NULL;
    int fast = 0, safe, guard_pc = -1;
    (void)guard;
    (void)run;
    (void)generic;
    if (info->native_only) {
        JS_ThrowTypeError(ctx, "cannot recompile native metadata");
        return -1;
    }
    if (symbol >= INT_MAX || symbol < e->base) {
        JS_ThrowRangeError(ctx, "too many AOT functions");
        return -1;
    }
    safe = JS_WhaleRenderConservative(ctx, info, symbol, e->c);
    if (safe < 0)
        return -1;
    if (!safe) {
        JS_ThrowInternalError(ctx, "cannot lower AOT function %u", symbol);
        return -1;
    }
    e->stats.conservative++;
    if (index && numeric_types(types) && JS_WhaleGetJitMode(ctx) != JS_JIT_OFF) {
        fast = JS_WhaleRenderNumeric(ctx, info, symbol, &source, &guard_pc);
        if (fast < 0)
            return -1;
        if (fast) {
            dbuf_putstr(e->c, source);
            js_free(ctx, source);
            dbuf_printf(e->c, "static double leaf_%u(double *args, int *deopt) {\n"
                    "    return whale_core_%u(0, 0, args, deopt, 0, 0);\n}\n", symbol, symbol);
            e->stats.numeric++;
        }
    }
    if (e->count == e->capacity) {
        unsigned cap = e->capacity ? e->capacity * 2 : 8;
        EntrySpec *entries;
        if (cap <= e->capacity || SIZE_MAX / cap < sizeof(*entries)) {
            JS_ThrowOutOfMemory(ctx);
            return -1;
        }
        entries = js_realloc(ctx, e->entries, cap * sizeof(*entries));
        if (!entries)
            return -1;
        e->capacity = cap;
        e->entries = entries;
    }
    e->entries[e->count++] = (EntrySpec){index, (unsigned)(guard_pc + 1),
                                         info->arg_count, fast, safe};
    return 0;
}

static int emit_unit(JSContext *ctx, Emitter *e, JSValueConst code, unsigned id)
{
    DynBuf *c = e->c;
    uint8_t *data;
    size_t size;
    e->base += e->index;
    e->count = e->index = 0;
    if (JS_WhaleVisitAOTFunctions(ctx, code, emit_function, e) < 0)
        return -1;
    data = JS_WriteObject(ctx, &size, code, JS_WRITE_OBJ_BYTECODE | JS_WHALE_NATIVE_METADATA);
    if (!data)
        return -1;
    if (size > UINT_MAX) {
        js_free(ctx, data);
        JS_ThrowRangeError(ctx, "AOT unit too large");
        return -1;
    }
    dbuf_printf(c, "static const JSWhaleAOTEntry entries_%u[] = {\n", id);
    for (unsigned i = 0; i < e->count; i++) {
        EntrySpec *f = e->entries + i;
        unsigned symbol = e->base + f->index;
        dbuf_printf(c, "    {%u, %d, ", f->index, f->argc);
        if (f->fast) dbuf_printf(c, "leaf_%u", symbol);
        else dbuf_putc(c, '0');
        if (f->safe) dbuf_printf(c, ", whale_safe_%u", symbol);
        else dbuf_putstr(c, ", 0");
        dbuf_printf(c, ", %u},\n", f->self_guard);
    }
    dbuf_printf(c, "    {0, 0, 0, 0, 0}\n};\nstatic const unsigned char metadata_%u[] = {", id);
    for (size_t i = 0; i < size; i++)
        dbuf_printf(c, "%s%u,", i % 20 ? "" : "\n    ", data[i]);
    dbuf_putstr(c, "\n};\n");
    js_free(ctx, data);
    return 0;
}

/* All module names are data, including quotes, line breaks and non-ASCII.
   Fixed-width octal escapes also avoid host/target execution charset issues. */
static void emit_name(DynBuf *c, const char *name)
{
    if (!name) {
        dbuf_putc(c, '0');
        return;
    }
    dbuf_putc(c, '"');
    while (*name)
        dbuf_printf(c, "\\%03o", (unsigned char)*name++);
    dbuf_putc(c, '"');
}

static int emit_program(JSContext *ctx, const JSValue *compiled, unsigned count,
                           DynBuf *c, DynBuf *h, JSWhaleAOTStats *stats)
{
    Emitter e = { .c = c };
    const char **names;
    int rc = -1;
    if (!compiled || !count || SIZE_MAX / count < sizeof(*names)) {
        JS_ThrowTypeError(ctx, "expected compile-only input");
        return -1;
    }
    names = js_mallocz(ctx, count * sizeof(*names));
    if (!names)
        return -1;
    for (unsigned i = 0; i < count; i++) {
        if (!i && JS_VALUE_GET_TAG(compiled[i]) == JS_TAG_FUNCTION_BYTECODE)
            continue;
        if (!JS_IsModule(compiled[i])) {
            JS_ThrowTypeError(ctx, "expected a module at unit %u", i);
            goto done;
        }
        names[i] = module_name(ctx, compiled[i]);
        if (!names[i])
            goto done;
        for (unsigned j = 0; j < i; j++) {
            if (names[j] && !strcmp(names[j], names[i])) {
                JS_ThrowTypeError(ctx, "duplicate module '%s'", names[i]);
                goto done;
            }
        }
    }
    dbuf_putstr(h, "#ifndef WHALE_PROGRAM_H\n#define WHALE_PROGRAM_H\n"
          "int whale_program(int argc, char **argv);\n#endif\n");
    /* The JIT's double core has its own scratch type. The conservative
       body accesses real QuickJS cells, including 32-bit NaN boxing. */
    dbuf_putstr(c, "/* Generated by whalec. Link with libwhalejs-aot. */\n"
          "#ifndef __INT64_TYPE__\n#define __INT64_TYPE__ long long\n#endif\n"
          "typedef union JSValueUnion { int int32; double float64; void *ptr; int short_big_int; } JSValueUnion;\n"
          "typedef struct JSValue { JSValueUnion u; __INT64_TYPE__ tag; } JSValue;\n"
          "#if defined(__i386__) || defined(_M_IX86) || __SIZEOF_POINTER__ == 4\n"
          "typedef struct __attribute__((may_alias)) { union { int int32; } u; int tag; } Cell;\n"
          "#define IS_REF(v) ((unsigned)(v).tag >= (unsigned)-9)\n"
          "#else\n"
          "typedef JSValue Cell;\n"
          "#define IS_REF(v) ((v).tag < 0)\n"
          "#endif\n"
          "enum { T_INT, T_BOOL, T_NULL, T_UNDEFINED, T_UNINITIALIZED, T_CATCH, T_DOUBLE = 8 };\n");
    dbuf_putstr(c, aot_abi);
    dbuf_putstr(c, native_abi);
    for (unsigned i = 0; i < count; i++)
        if (emit_unit(ctx, &e, compiled[i], i) < 0)
            goto done;
    dbuf_putstr(c, "static const JSWhaleAOTUnit units[] = {\n");
    for (unsigned i = 0; i < count; i++) {
        dbuf_putstr(c, "    {");
        emit_name(c, names[i]);
        dbuf_printf(c, ", metadata_%u, sizeof(metadata_%u), entries_%u, "
                "sizeof(entries_%u) / sizeof(JSWhaleAOTEntry) - 1},\n", i, i, i, i);
    }
    dbuf_printf(c, "};\nint whale_program(int argc, char **argv) {\n"
            "    return JS_WhaleAOTRunProgram(units, %u, argc, argv);\n"
            "}\n#ifndef WHALE_AOT_NO_MAIN\n"
            "int main(int argc, char **argv) { return whale_program(argc, argv); }\n"
            "#endif\n", count);
    if (dbuf_putc(c, 0) || dbuf_putc(h, 0) || dbuf_error(c) || dbuf_error(h)) {
        JS_ThrowOutOfMemory(ctx);
        goto done;
    }
    e.stats.units = count;
    if (stats)
        *stats = e.stats;
    rc = (int)e.stats.numeric;
done:
    for (unsigned i = 0; i < count; i++)
        JS_FreeCString(ctx, names[i]);
    js_free(ctx, names);
    js_free(ctx, e.entries);
    return rc;
}

int JS_WhaleAOTEmitBuffer(JSContext *ctx, const JSValue *compiled, unsigned count,
                          char **c, char **h, JSWhaleAOTStats *stats)
{
    DynBuf body, header;
    if (!c || !h || c == h) {
        JS_ThrowTypeError(ctx, "expected two distinct output buffers");
        return -1;
    }
    *c = *h = NULL;
    dbuf_init(&body);
    dbuf_init(&header);
    int rc = emit_program(ctx, compiled, count, &body, &header, stats);
    if (rc < 0) {
        dbuf_free(&body);
        dbuf_free(&header);
    } else {
        *c = (char *)body.buf;
        *h = (char *)header.buf;
    }
    return rc;
}

int JS_WhaleAOTEmitProgram(JSContext *ctx, const JSValue *compiled, unsigned count,
                           FILE *c, FILE *h, JSWhaleAOTStats *stats)
{
    char *body, *header;
    if (!c || !h || c == h) {
        JS_ThrowTypeError(ctx, "expected two distinct output streams");
        return -1;
    }
    int rc = JS_WhaleAOTEmitBuffer(ctx, compiled, count, &body, &header, stats);
    if (rc < 0)
        return -1;
    if (fputs(body, c) < 0 || fputs(header, h) < 0 || fflush(c) || fflush(h)) {
        JS_ThrowInternalError(ctx, "cannot write AOT output");
        rc = -1;
    }
    free(body);
    free(header);
    return rc;
}

int JS_WhaleAOTEmit(JSContext *ctx, JSValueConst compiled, FILE *c, FILE *h)
{
    JSValue unit = JS_DupValue(ctx, compiled);
    int rc = JS_WhaleAOTEmitProgram(ctx, &unit, 1, c, h, NULL);
    JS_FreeValue(ctx, unit);
    return rc;
}

#endif /* !WHALE_AOT_RUNTIME_ONLY */

typedef struct {
    const JSWhaleAOTEntry *entries;
    unsigned index, next, count;
    int install;
} Binder;

static int bind_function(void *opaque, JSContext *ctx, const JSWhaleFuncInfo *info,
                         uint32_t types, JSWhaleNumericFn *run,
                         JSWhaleConservativeFn *safe, unsigned *guard)
{
    Binder *b = opaque;
    unsigned index = b->index++;
    const JSWhaleAOTEntry *entry;
    (void)types;
    if (info->native_only && (b->next == b->count ||
        b->entries[b->next].index != index || !b->entries[b->next].safe)) {
        JS_ThrowTypeError(ctx, "missing native entry at function %u", index);
        return -1;
    }
    if (b->next == b->count)
        return 0;
    entry = b->entries + b->next;
    if (entry->index > index)
        return 0;
    if (entry->index != index || (!entry->run && !entry->safe) ||
        entry->argc != info->arg_count ||
        (entry->self_guard && (!entry->run ||
         (entry->self_guard > INT_MAX ? ~entry->self_guard >= (unsigned)info->closure_var_count
                                     : entry->self_guard > (unsigned)info->byte_code_len))) ||
        (entry->run && (!index || !info->is_normal || entry->argc > 8))) {
        JS_ThrowTypeError(ctx, "invalid native entry at function %u", index);
        return -1;
    }
    if (b->install) {
        *run = entry->run;
        *safe = entry->safe;
        *guard = entry->self_guard;
    }
    b->next++;
    return 0;
}

int JS_WhaleAOTBind(JSContext *ctx, JSValueConst compiled,
                    const JSWhaleAOTEntry *entries, unsigned count)
{
    Binder b = { .entries = entries, .count = count };
    if (count && (!entries || count > INT_MAX)) {
        JS_ThrowTypeError(ctx, "invalid native table");
        return -1;
    }
    /* Validate the whole table before changing the first function. */
    if (JS_WhaleVisitAOTFunctions(ctx, compiled, bind_function, &b) < 0)
        return -1;
    if (b.next != count) {
        JS_ThrowTypeError(ctx, "native entry outside bytecode tree");
        return -1;
    }
    b.index = b.next = 0;
    b.install = 1;
    if (JS_WhaleVisitAOTFunctions(ctx, compiled, bind_function, &b) < 0)
        return -1;
    return (int)b.next;
}

typedef struct {
    const JSWhaleAOTUnit *units;
    unsigned count;
} Program;

static JSValue read_unit(JSContext *ctx, const JSWhaleAOTUnit *unit, int main)
{
    JSValue code;
    if (!unit->data || !unit->size)
        return JS_ThrowTypeError(ctx, "empty AOT unit");
    int flags = JS_READ_OBJ_BYTECODE;
    if (unit->data[0] & 128)
        flags |= JS_WHALE_NATIVE_METADATA;
    code = JS_ReadObject(ctx, unit->data, unit->size, flags);
    if (JS_IsException(code))
        return code;
    if (JS_IsModule(code)) {
        const char *actual = module_name(ctx, code);
        if (!actual)
            goto fail;
        int match = !unit->name || !strcmp(unit->name, actual);
        JS_FreeCString(ctx, actual);
        if (!match) {
            JS_ThrowTypeError(ctx, "incorrect AOT module name");
            goto fail;
        }
        if (js_module_set_import_meta(ctx, code, false, main) < 0)
            goto fail;
    } else if (!main || unit->name) {
        JS_ThrowTypeError(ctx, "expected AOT module");
        goto fail;
    }
    if (JS_WhaleAOTBind(ctx, code, unit->entries, unit->count) < 0)
        goto fail;
    return code;
fail:
    JS_FreeValue(ctx, code);
    return JS_EXCEPTION;
}

static JSModuleDef *load_module(JSContext *ctx, const char *name, void *opaque)
{
    const Program *p = opaque;
    for (unsigned i = 1; i < p->count; i++) {
        const JSWhaleAOTUnit *unit = p->units + i;
        if (unit->name && !strcmp(name, unit->name)) {
            JSValue obj = read_unit(ctx, unit, 0);
            if (JS_IsException(obj))
                return NULL;
            JSModuleDef *module = JS_VALUE_GET_PTR(obj);
            JS_FreeValue(ctx, obj); /* retained by the module cache */
            return module;
        }
    }
    JS_ThrowReferenceError(ctx, "module '%s' was not included in this AOT program", name);
    return NULL;
}

int JS_WhaleAOTRunProgram(const JSWhaleAOTUnit *units, unsigned count,
                          int argc, char **argv)
{
    Program p = {units, count};
    JSRuntime *rt;
    JSContext *ctx;
    JSValue code, result;
    int status = 1;
    if (!units || !count)
        return 1;
    rt = JS_NewRuntime();
    if (!rt)
        return 1;
    js_std_init_handlers(rt);
    JS_SetModuleLoaderFunc(rt, NULL, load_module, &p);
    ctx = JS_NewContext(rt);
    if (!ctx)
        goto cleanup;
    JS_WhaleSetJitMode(ctx, JS_JIT_OFF);
    js_std_add_helpers(ctx, argc, argv);
    code = read_unit(ctx, units, 1);
    if (JS_IsException(code))
        goto fail;
    if (JS_IsModule(code)) {
        if (JS_ResolveModule(ctx, code) < 0) {
            JS_FreeValue(ctx, code);
            goto fail;
        }
        result = JS_EvalFunction(ctx, code);
        if (!JS_IsException(result))
            result = js_std_await(ctx, result);
    } else {
        result = JS_EvalFunction(ctx, code);
    }
    if (JS_IsException(result))
        goto fail;
    JS_FreeValue(ctx, result);
    status = js_std_loop(ctx) != 0;
    goto cleanup;
fail:
    js_std_dump_error(ctx);
cleanup:
    js_std_free_handlers(rt);
    if (ctx)
        JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return status;
}

int JS_WhaleAOTRun(const unsigned char *data, unsigned size,
                   const JSWhaleAOTEntry *entries, unsigned count,
                   int argc, char **argv)
{
    JSWhaleAOTUnit unit = {NULL, data, size, entries, count};
    return JS_WhaleAOTRunProgram(&unit, 1, argc, argv);
}
