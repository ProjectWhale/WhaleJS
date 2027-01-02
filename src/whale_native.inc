/* The generated translation unit owns control flow and static slot indices.
   These operations use the same primitives and ownership rules as QuickJS. */
#include "whale_native.h"

void whale_slots(void *opaque, void **slots)
{
    WhaleSafeFrame *f = opaque;
    slots[0] = f->stack_buf;
    slots[1] = f->arg_buf;
    slots[2] = f->var_buf;
    slots[3] = f->b->cpool;
}

void whale_live(void *opaque, unsigned depth)
{
    WhaleSafeFrame *f = opaque;
    f->sp = f->stack_buf + depth;
}

int whale_raise(void *opaque, unsigned next, unsigned depth)
{
    WhaleSafeFrame *f = opaque;
    f->pc = f->b->byte_code_buf + next;
    whale_live(f, depth);
    return WHALE_SAFE_THROW;
}

int whale_finish(void *opaque, unsigned next, unsigned depth, void *result, int suspend)
{
    WhaleSafeFrame *f = opaque;
    f->pc = f->b->byte_code_buf + next;
    whale_live(f, depth);
    f->ret_val = result ? *(JSValue *)result : JS_UNDEFINED;
    return suspend ? WHALE_SAFE_SUSPEND : WHALE_SAFE_DONE;
}

void whale_retain(void *cell)
{
    js_dup(*(JSValue *)cell);
}

void whale_release(void *opaque, void *cell)
{
    JS_FreeValue(((WhaleSafeFrame *)opaque)->ctx, *(JSValue *)cell);
}

void whale_assign(void *opaque, void *dst, void *src, int copy)
{
    JSValue value = src ? *(JSValue *)src : JS_UNINITIALIZED;
    set_value(((WhaleSafeFrame *)opaque)->ctx, dst, copy ? js_dup(value) : value);
}

void *whale_capture(void *opaque, unsigned slot)
{
    return ((WhaleSafeFrame *)opaque)->var_refs[slot]->pvalue;
}

int whale_tdz(void *opaque, unsigned slot, int captured)
{
    WhaleSafeFrame *f = opaque;
    JS_ThrowReferenceErrorUninitialized2(captured ? f->ctx : f->caller_ctx,
                                         f->b, slot, captured);
    return -1;
}

int whale_truth(void *opaque, void *cell)
{
    return JS_ToBoolFree(((WhaleSafeFrame *)opaque)->ctx, *(JSValue *)cell);
}

int whale_poll(void *opaque)
{
    return js_poll_interrupts(((WhaleSafeFrame *)opaque)->ctx);
}

int whale_this(void *opaque, void *out)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = f->this_obj;
    if (f->b->is_strict_mode || JS_IsObject(value))
        value = js_dup(value);
    else if (JS_IsNull(value) || JS_IsUndefined(value))
        value = js_dup(f->ctx->global_obj);
    else
        value = JS_ToObject(f->ctx, value);
    *(JSValue *)out = value;
    return JS_IsException(value);
}

int whale_closure(void *opaque, void *out, unsigned index)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = js_closure(f->ctx, js_dup(f->b->cpool[index]), f->var_refs, f->sf);
    *(JSValue *)out = value;
    return JS_IsException(value);
}

int whale_js_call(void *opaque, void *base, unsigned argc, int method, unsigned next)
{
    WhaleSafeFrame *f = opaque;
    JSValue *values = base;
    JSValue receiver = method ? values[0] : JS_UNDEFINED;
    JSValue result;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    result = JS_CallInternal(f->ctx, values[method], receiver, JS_UNDEFINED,
                             argc, vc(values + method + 1), 0);
    if (JS_IsException(result))
        return -1;
    for (unsigned i = 0; i < argc + method + 1; i++)
        JS_FreeValue(f->ctx, values[i]);
    values[0] = result;
    return 0;
}

/* An atom's relocated index belongs to the destination JSRuntime. */
static JSAtom whale_atom(WhaleSafeFrame *f, unsigned pos)
{
    f->sf->cur_pc = f->b->byte_code_buf + pos + 5;
    return get_u32(f->b->byte_code_buf + pos + 1);
}

static JSAtom whale_declaration_atom(WhaleSafeFrame *f, unsigned pos)
{
    f->sf->cur_pc = f->b->byte_code_buf + pos + 6;
    return get_u32(f->b->byte_code_buf + pos + 1);
}

int whale_literal(void *opaque, void *out, unsigned pos)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = JS_AtomToValue(f->ctx, whale_atom(f, pos));
    *(JSValue *)out = value;
    return JS_IsException(value);
}

int whale_object(void *opaque, void *out)
{
    JSValue value = JS_NewObject(((WhaleSafeFrame *)opaque)->ctx);
    *(JSValue *)out = value;
    return JS_IsException(value);
}

int whale_array(void *opaque, void *base, unsigned count)
{
    JSValue value = JS_NewArrayFrom(((WhaleSafeFrame *)opaque)->ctx, count, base);
    *(JSValue *)base = value;
    return JS_IsException(value);
}

int whale_element(void *opaque, void *base, unsigned next, int keep)
{
    WhaleSafeFrame *f = opaque;
    JSValue *v = base;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    JSValue value = JS_GetPropertyValue(f->ctx, v[0], v[1]);
    if (!keep)
        JS_FreeValue(f->ctx, v[0]);
    v[keep] = value;
    return JS_IsException(value);
}

int whale_set_element(void *opaque, void *base, unsigned next)
{
    WhaleSafeFrame *f = opaque;
    JSValue *v = base;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    int rc = JS_SetPropertyValue(f->ctx, v[0], v[1], v[2], JS_PROP_THROW_STRICT);
    JS_FreeValue(f->ctx, v[0]);
    return rc < 0;
}

int whale_length(void *opaque, void *cell, unsigned next)
{
    WhaleSafeFrame *f = opaque;
    JSValue *v = cell;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    JSValue value = JS_GetPropertyInternal(f->ctx, *v, JS_ATOM_length, *v, false);
    if (JS_IsException(value))
        return -1;
    JS_FreeValue(f->ctx, *v);
    *v = value;
    return 0;
}

int whale_construct(void *opaque, void *base, unsigned argc, unsigned next)
{
    WhaleSafeFrame *f = opaque;
    JSValue *v = base;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    JSValue result = JS_CallConstructorInternal(f->ctx, v[0], v[1], argc, vc(v + 2), 0);
    if (JS_IsException(result))
        return -1;
    for (unsigned i = 0; i < argc + 2; i++)
        JS_FreeValue(f->ctx, v[i]);
    v[0] = result;
    return 0;
}

int whale_throw_value(void *opaque, void *cell, unsigned next, unsigned depth)
{
    JS_Throw(((WhaleSafeFrame *)opaque)->ctx, *(JSValue *)cell);
    return whale_raise(opaque, next, depth);
}

int whale_iterate(void *opaque, void *base, unsigned next, int async)
{
    WhaleSafeFrame *f = opaque;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    return js_for_of_start(f->ctx, (JSValue *)base + 1, async);
}

int whale_advance(void *opaque, void *out, unsigned next, int offset)
{
    WhaleSafeFrame *f = opaque;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    return js_for_of_next(f->ctx, out, offset);
}

int whale_close_iterator(void *opaque, void *cell, unsigned next)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = *(JSValue *)cell;
    if (JS_IsUndefined(value))
        return 0;
    f->sf->cur_pc = f->b->byte_code_buf + next;
    if (JS_IteratorClose(f->ctx, value, false))
        return -1;
    JS_FreeValue(f->ctx, value);
    return 0;
}

int whale_method(void *opaque, void *base, unsigned pos, unsigned enumerable)
{
    WhaleSafeFrame *f = opaque;
    JSValue *v = base;
    JSAtom atom = whale_declaration_atom(f, pos);
    int flags = JS_PROP_HAS_CONFIGURABLE | JS_PROP_CONFIGURABLE |
                JS_PROP_HAS_ENUMERABLE | JS_PROP_THROW | JS_PROP_HAS_VALUE |
                JS_PROP_HAS_WRITABLE | JS_PROP_WRITABLE;
    if (enumerable)
        flags |= JS_PROP_ENUMERABLE;
    int rc = js_method_set_properties(f->ctx, v[1], atom, flags, v[0]);
    if (rc >= 0)
        rc = JS_DefineProperty(f->ctx, v[0], atom, v[1], JS_UNDEFINED, JS_UNDEFINED, flags);
    JS_FreeValue(f->ctx, v[1]);
    return rc < 0;
}

int whale_property(void *opaque, void *base, unsigned pos, int keep)
{
    WhaleSafeFrame *f = opaque;
    JSValue *values = base;
    JSAtom atom = whale_atom(f, pos);
    JSValue value = JS_GetPropertyInternal(f->ctx, values[0], atom, values[0], false);
    if (JS_IsException(value))
        return -1;
    if (!keep)
        JS_FreeValue(f->ctx, values[0]);
    values[keep] = value;
    return 0;
}

int whale_store_property(void *opaque, void *base, unsigned pos, int define)
{
    WhaleSafeFrame *f = opaque;
    JSValue *values = base;
    JSAtom atom = whale_atom(f, pos);
    if (define)
        return JS_DefinePropertyValue(f->ctx, values[0], atom, values[1],
                                       JS_PROP_C_W_E | JS_PROP_THROW) < 0;
    int rc = JS_SetPropertyInternal2(f->ctx, values[0], atom, values[1], values[0],
                                     JS_PROP_THROW_STRICT);
    JS_FreeValue(f->ctx, values[0]);
    return rc < 0;
}

int whale_global(void *opaque, void *out, unsigned pos, int required)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = JS_GetGlobalVar(f->ctx, whale_atom(f, pos), required);
    *(JSValue *)out = value;
    return JS_IsException(value);
}

int whale_set_global(void *opaque, void *cell, unsigned pos, int init)
{
    WhaleSafeFrame *f = opaque;
    return JS_SetGlobalVar(f->ctx, whale_atom(f, pos), *(JSValue *)cell, init) < 0;
}

int whale_check_declaration(void *opaque, unsigned pos, unsigned flags)
{
    WhaleSafeFrame *f = opaque;
    return JS_CheckDefineGlobalVar(f->ctx, whale_declaration_atom(f, pos), flags);
}

int whale_declare(void *opaque, unsigned pos, unsigned flags)
{
    WhaleSafeFrame *f = opaque;
    return JS_DefineGlobalVar(f->ctx, whale_declaration_atom(f, pos), flags);
}

int whale_declare_function(void *opaque, void *cell, unsigned pos, unsigned flags)
{
    WhaleSafeFrame *f = opaque;
    JSValue value = *(JSValue *)cell;
    if (JS_DefineGlobalFunction(f->ctx, whale_declaration_atom(f, pos), value, flags))
        return -1;
    JS_FreeValue(f->ctx, value);
    return 0;
}

/* Each slow binary primitive operates on an owned pair and leaves the
   result in the first slot. On exception it clears both operands. */
#define WHALE_BINARY(name, expr)                                    \
    int whale_js_##name(void *opaque, void *pair, unsigned next)     \
    {                                                               \
        WhaleSafeFrame *f = opaque;                                 \
        JSContext *ctx = f->ctx;                                    \
        JSValue *sp = (JSValue *)pair + 2;                          \
        f->sf->cur_pc = f->b->byte_code_buf + next;                 \
        return (expr);                                              \
    }
WHALE_BINARY(add, js_add_slow(ctx, sp))
WHALE_BINARY(sub, js_binary_arith_slow(ctx, sp, OP_sub))
WHALE_BINARY(mul, js_binary_arith_slow(ctx, sp, OP_mul))
WHALE_BINARY(div, js_binary_arith_slow(ctx, sp, OP_div))
WHALE_BINARY(lt, js_relational_slow(ctx, sp, OP_lt))
WHALE_BINARY(lte, js_relational_slow(ctx, sp, OP_lte))
WHALE_BINARY(gt, js_relational_slow(ctx, sp, OP_gt))
WHALE_BINARY(gte, js_relational_slow(ctx, sp, OP_gte))
WHALE_BINARY(eq, js_eq_slow(ctx, sp, false))
WHALE_BINARY(neq, js_eq_slow(ctx, sp, true))
WHALE_BINARY(strict_eq, js_strict_eq_slow(ctx, sp, false))
WHALE_BINARY(strict_neq, js_strict_eq_slow(ctx, sp, true))
WHALE_BINARY(mod, js_binary_arith_slow(ctx, sp, OP_mod))
WHALE_BINARY(shr, js_shr_slow(ctx, sp))
WHALE_BINARY(or, js_binary_logic_slow(ctx, sp, OP_or))
WHALE_BINARY(xor, js_binary_logic_slow(ctx, sp, OP_xor))
WHALE_BINARY(and, js_binary_logic_slow(ctx, sp, OP_and))
WHALE_BINARY(instanceof, js_operator_instanceof(ctx, sp))
#undef WHALE_BINARY

#define WHALE_UNARY(name, fn)                                         \
    int whale_js_##name(void *opaque, void *cell, unsigned next)       \
    {                                                                 \
        WhaleSafeFrame *f = opaque;                                   \
        f->sf->cur_pc = f->b->byte_code_buf + next;                   \
        return fn(f->ctx, (JSValue *)cell + 1, OP_##name);            \
    }
WHALE_UNARY(neg, js_unary_arith_slow)
WHALE_UNARY(inc, js_unary_arith_slow)
WHALE_UNARY(dec, js_unary_arith_slow)
WHALE_UNARY(post_inc, js_post_inc_slow)
WHALE_UNARY(post_dec, js_post_inc_slow)
#undef WHALE_UNARY
