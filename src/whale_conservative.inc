/* Guard recursive inlining without calling a getter or a proxy. A different
   closure over the same bytecode is a different function. */
static bool whale_self_matches(JSFunctionBytecode *b, JSObject *fn)
{
    JSContext *ctx = b->realm;
    unsigned offset = b->whale_self_guard - 1;
    unsigned slot;
    JSValue value;
    if (b->whale_self_guard <= INT_MAX) {
        JSProperty *pr;
        JSShapeProperty *shape;
        JSAtom name;
        if (offset + 5 > (unsigned)b->byte_code_len ||
            b->byte_code_buf[offset] != (b->whale_native_only ? 1 : OP_get_var))
            return false;
        name = get_u32(b->byte_code_buf + offset + 1);
        shape = find_own_property(&pr, JS_VALUE_GET_OBJ(ctx->global_var_obj), name);
        if (!shape)
            shape = find_own_property(&pr, JS_VALUE_GET_OBJ(ctx->global_obj), name);
        if (!shape || (shape->flags & JS_PROP_TMASK))
            return false;
        value = pr->u.value;
    } else {
        slot = ~b->whale_self_guard;
        if (slot >= b->closure_var_count || !fn->u.func.var_refs ||
            !fn->u.func.var_refs[slot])
            return false;
        value = *fn->u.func.var_refs[slot]->pvalue;
    }
    return JS_IsObject(value) && JS_VALUE_GET_OBJ(value) == fn;
}

/* Included in quickjs.c. The C entry borrows the engine's real frame.
   Its instruction addresses are source positions for exceptions, relocated
   atoms and resumptions. Native control flow is emitted by the compiler. */
typedef struct {
    JSContext *caller_ctx, *ctx;
    JSFunctionBytecode *b;
    JSStackFrame *sf;
    JSVarRef **var_refs;
    JSValue *stack_buf, *arg_buf, *var_buf, *sp;
    JSValueConst *argv;
    int argc;
    JSValueConst this_obj, new_target, func_obj;
    JSValue ret_val;
    uint8_t *pc;
} WhaleSafeFrame;

enum {
    WHALE_SAFE_THROW = -1,
    WHALE_SAFE_NEXT,
    WHALE_SAFE_DONE,
    WHALE_SAFE_SUSPEND,
};

#include "whale_native.inc"

unsigned whale_safe_position(void *opaque)
{
    WhaleSafeFrame *f = opaque;
    return (unsigned)(f->pc - f->b->byte_code_buf);
}

int whale_safe_invalid(void *opaque)
{
    WhaleSafeFrame *f = opaque;
    JS_ThrowInternalError(f->ctx, "invalid AOT continuation");
    return WHALE_SAFE_THROW;
}

/* Each externally callable operation has a fixed opcode. Shared tails
   (for example call0, call1 and call) use a private inline function with
   that constant, so the generated program has no opcode dispatch loop.
   Match the interpreter's local names to share the exact same JS semantics. */
#define WHALE_BEGIN(name)                                                    \
    static inline int whale_group_##name(WhaleSafeFrame *f, unsigned off,    \
                                          unsigned imm, unsigned extra,       \
                                          int opcode)                         \
    {                                                                         \
        JSContext *ctx = f->ctx, *caller_ctx __maybe_unused = f->caller_ctx;  \
        JSRuntime *rt __maybe_unused = ctx->rt;                               \
        JSStackFrame *sf = f->sf;                                             \
        JSObject *p __maybe_unused = JS_VALUE_GET_OBJ(sf->cur_func);          \
        JSFunctionBytecode *b = f->b;                                         \
        JSVarRef **var_refs __maybe_unused = f->var_refs;                     \
        JSValue *var_buf __maybe_unused = f->var_buf;                         \
        JSValue *arg_buf __maybe_unused = f->arg_buf;                         \
        JSValue *stack_buf __maybe_unused = f->stack_buf;                     \
        JSValue *sp = f->sp, *call_argv __maybe_unused;                       \
        JSValueConst *argv __maybe_unused = f->argv;                          \
        JSValueConst new_target __maybe_unused = f->new_target;               \
        JSValueConst this_obj __maybe_unused = f->this_obj;                   \
        JSValueConst func_obj __maybe_unused = f->func_obj;                   \
        JSValue ret_val = JS_UNDEFINED;                                       \
        int argc __maybe_unused = f->argc;                                    \
        int i __maybe_unused, call_argc __maybe_unused;                       \
        uint8_t *pc = b->byte_code_buf + off + 1;                            \
        int status;                                                           \
        (void)imm; (void)extra;                                               \
        if (0) { goto next; goto exception; goto done; goto done_generator; } \
        switch (opcode) {
#define WHALE_ALIAS(name, group)                                              \
    int whale_op_##name(void *opaque, unsigned off, unsigned imm, unsigned extra) \
    {                                                                         \
        return whale_group_##group(opaque, off, imm, extra, OP_##name);        \
    }
#define WHALE_END(name)                                                       \
        }                                                                     \
        return whale_safe_invalid(f);                                         \
    done_generator:                                                           \
        f->ret_val = ret_val;                                                 \
        status = WHALE_SAFE_SUSPEND;                                          \
        goto finish;                                                          \
    done:                                                                     \
        f->ret_val = ret_val;                                                 \
        status = WHALE_SAFE_DONE;                                             \
        goto finish;                                                          \
    exception:                                                                \
        status = WHALE_SAFE_THROW;                                            \
        goto finish;                                                          \
    next:                                                                     \
        status = WHALE_SAFE_NEXT;                                             \
    finish:                                                                   \
        f->pc = pc;                                                           \
        f->sp = sp;                                                           \
        return status;                                                        \
    }                                                                         \
    WHALE_ALIAS(name, name)
#define CASE(op) case op
#define BREAK goto next
#define WHALE_IMM(value) imm
#define WHALE_EXTRA(value) ((int)extra)
#define WHALE_READ8() (pc++, imm)
#define WHALE_BACKEDGE(ctx, b) ((void)0)
#include "whale_operations.inc"
#undef WHALE_BEGIN
#undef WHALE_END
#undef WHALE_ALIAS
#undef CASE
#undef BREAK
#undef WHALE_IMM
#undef WHALE_EXTRA
#undef WHALE_READ8
#undef WHALE_BACKEDGE
