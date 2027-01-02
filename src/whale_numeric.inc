/* Portable counterpart of the JIT numeric core. In particular a recursive
   JIT core normally needs a live frame, process-local closure pointers and
   JS_WhaleCheckStack(ctx). Offline code must also work in a different process
   and with no JIT. Use the JIT's decoders and scalar types, but have the
   engine check the binding once and emit only side-effect-free C here. */
#include <limits.h>
#include "dtoa.h"

typedef struct {
    int guard_pc, has_loop, writes_args;
    uint8_t target[4096];
} WhaleNumericFlow;

static int whale_numeric_binding(int op)
{
    return op == OP_get_var || op == OP_get_var_ref || op == OP_get_var_ref_check ||
           (op >= OP_get_var_ref0 && op <= OP_get_var_ref3);
}

static int whale_numeric_jump(const uint8_t *pc, int pos, int size)
{
    int op = pc[pos];
    if (op != OP_if_false && op != OP_if_true && op != OP_goto &&
        op != OP_if_false8 && op != OP_if_true8 && op != OP_goto8 && op != OP_goto16)
        return -1;
    int offset = size == 2 ? (int8_t)pc[pos + 1] :
                 size == 3 ? (int16_t)whale_get_u16(pc + pos + 1) :
                 (int32_t)whale_get_u32(pc + pos + 1);
    /* Let the scan reject even a corrupt negative target, keeping -1
       reserved for instructions that do not branch. */
    if (offset < -pos - 1 || offset > INT_MAX - pos - 1)
        return INT_MAX;
    return pos + 1 + offset;
}

static int whale_numeric_scan(const JSWhaleFuncInfo *info, WhaleNumericFlow *flow)
{
    const uint8_t *pc = info->byte_code;
    int len = info->byte_code_len;
    if (!info->is_normal || info->var_ref_count || info->arg_count > 8 ||
        info->var_count > 32 || info->stack_size > 32 || len <= 0 ||
        len > (int)sizeof(flow->target) || !info->stack_level ||
        info->stack_level_len != len)
        return 0;
    for (int pos = 0, size; pos < len; pos += size) {
        int op = pc[pos];
        size = whale_op_size_of(op);
        if (size <= 0 || size > len - pos)
            return 0;
        if (op == OP_put_arg || op == OP_set_arg ||
            (op >= OP_put_arg0 && op <= OP_set_arg3))
            flow->writes_args = 1;
        if (whale_numeric_binding(op)) {
            /* All call targets must be reads of exactly one binding. */
            int guard = flow->guard_pc;
            if (guard < 0)
                flow->guard_pc = pos;
            else if (pc[guard] != op || memcmp(pc + guard, pc + pos, size))
                return 0;
        }
        int target = whale_numeric_jump(pc, pos, size);
        if (target >= 0) {
            /* No expression temporary may cross a join. Locals, including
               their initialized bits, are real C variables on either edge. */
            if (target >= len || info->stack_level[target] != 0)
                return 0;
            flow->target[target] = 1;
            if (target <= pos)
                flow->has_loop = 1;
        }
    }
    return 1;
}

typedef struct {
    int type;
    char text[32]; /* a double literal, an immutable argument or a C temporary */
} WhaleNumericValue;

static void whale_numeric_temp(WhaleNumericValue *values, int slot, int type)
{
    values[slot].type = type;
    snprintf(values[slot].text, sizeof(values[slot].text), "v%d", slot);
}

static void whale_numeric_check_local(DynBuf *out, int local)
{
    dbuf_printf(out, "    if (!(initialized & (1u << %d))) { *deopt = 1; return 0; }\n",
                local);
}

static int whale_numeric_body(DynBuf *out, const JSWhaleFuncInfo *info,
                              const WhaleNumericFlow *flow, unsigned index)
{
    static const char *const binary[] = {
        [JS_OP_ADD] = "+", [JS_OP_SUB] = "-", [JS_OP_MUL] = "*", [JS_OP_DIV] = "/",
        [JS_OP_LT] = "<", [JS_OP_LE] = "<=", [JS_OP_GT] = ">", [JS_OP_GE] = ">=",
        [JS_OP_EQ] = "==", [JS_OP_NE] = "!="
    };
    const uint8_t *pc = info->byte_code;
    int len = info->byte_code_len, sp = 0, recursive = flow->guard_pc >= 0;
    WhaleNumericValue v[32];
    for (int pos = 0, size; pos < len; pos += size) {
        int op = pc[pos], local, arg, n, is_ctor, cmp, bin, target;
        double number;
        size = whale_op_size_of(op);
        if (info->stack_level[pos] != sp || sp > info->stack_size)
            return 0;
        if (flow->target[pos])
            dbuf_printf(out, "L%d: ;\n", pos);
        if (whale_push_lit(pc, len, pos, &number, &n) || op == OP_push_i32) {
            int value = op == OP_push_i32 ? (int32_t)whale_get_u32(pc + pos + 1) :
                                            (int)number;
            if (sp >= info->stack_size)
                return 0;
            v[sp].type = WHALE_T_NUM;
            snprintf(v[sp].text, sizeof(v[sp].text), "%d.0", value);
            sp++;
        } else if (op == OP_push_const || op == OP_push_const8) {
            unsigned k = size == 2 ? pc[pos + 1] : whale_get_u32(pc + pos + 1);
            JSDTOATempMem mem;
            if (sp >= info->stack_size || k >= (unsigned)info->cpool_count ||
                !whale_jit_unbox_num(NULL, info->cpool[k], &number) || !isfinite(number))
                return 0;
            /* At most 17 significant digits plus sign, dot and exponent.
               Always include an exponent to force floating-point division. */
            n = js_dtoa(v[sp].text, number, 10, 0,
                        JS_DTOA_EXP_ENABLED | JS_DTOA_MINUS_ZERO, &mem);
            v[sp].text[n] = '\0';
            v[sp++].type = WHALE_T_NUM;
        } else if (op == OP_push_true || op == OP_push_false) {
            if (sp >= info->stack_size)
                return 0;
            v[sp].type = WHALE_T_BOOL;
            strcpy(v[sp++].text, op == OP_push_true ? "1" : "0");
        } else if ((bin = whale_binop_op(op, &cmp)) >= 0) {
            if (sp < 2 || v[sp - 2].type != WHALE_T_NUM || v[sp - 1].type != WHALE_T_NUM)
                return 0;
            sp--;
            dbuf_printf(out, "    v%d = %s %s %s;\n", sp - 1, v[sp - 1].text,
                        binary[bin], v[sp].text);
            whale_numeric_temp(v, sp - 1, cmp ? WHALE_T_BOOL : WHALE_T_NUM);
        } else if ((local = whale_read_local(pc, pos)) >= 0 || op == OP_get_loc0_loc1) {
            n = op == OP_get_loc0_loc1 ? 2 : 1;
            if (n == 2)
                local = 0;
            if (local + n > info->var_count || sp + n > info->stack_size)
                return 0;
            for (int j = 0; j < n; j++, sp++) {
                whale_numeric_check_local(out, local + j);
                dbuf_printf(out, "    v%d = l%d;\n", sp, local + j);
                whale_numeric_temp(v, sp, WHALE_T_NUM);
            }
        } else if ((local = whale_writes_local(op, pc, pos)) >= 0) {
            if (local >= info->var_count || op == OP_put_loc_check_init)
                return 0;
            if (op == OP_set_loc_uninitialized) {
                dbuf_printf(out, "    initialized &= ~(1u << %d);\n", local);
                continue;
            }
            if (op == OP_put_loc_check || op == OP_add_loc ||
                op == OP_inc_loc || op == OP_dec_loc)
                whale_numeric_check_local(out, local);
            if (op == OP_inc_loc || op == OP_dec_loc) {
                dbuf_printf(out, "    l%d %c= 1.0;\n", local, op == OP_inc_loc ? '+' : '-');
                continue;
            }
            if (sp < 1 || v[sp - 1].type != WHALE_T_NUM)
                return 0;
            dbuf_printf(out, "    l%d %s= %s;\n", local, op == OP_add_loc ? "+" : "",
                        v[sp - 1].text);
            dbuf_printf(out, "    initialized |= 1u << %d;\n", local);
            if (op != OP_set_loc && op != OP_set_loc8 &&
                !(op >= OP_set_loc0 && op <= OP_set_loc3))
                sp--;
        } else if (op == OP_get_arg || (op >= OP_get_arg0 && op <= OP_get_arg3)) {
            arg = op == OP_get_arg ? (int)whale_get_u16(pc + pos + 1) : op - OP_get_arg0;
            if (arg >= info->arg_count || sp >= info->stack_size)
                return 0;
            if (flow->writes_args) {
                /* Snapshot before another operand can assign to this argument. */
                dbuf_printf(out, "    v%d = a%d;\n", sp, arg);
                whale_numeric_temp(v, sp, WHALE_T_NUM);
            } else {
                v[sp].type = WHALE_T_NUM;
                snprintf(v[sp].text, sizeof(v[sp].text), "a%d", arg);
            }
            sp++;
        } else if (op == OP_put_arg || op == OP_set_arg ||
                   (op >= OP_put_arg0 && op <= OP_set_arg3)) {
            int keep = op == OP_set_arg || (op >= OP_set_arg0 && op <= OP_set_arg3);
            arg = size == 3 ? (int)whale_get_u16(pc + pos + 1) :
                  op - (keep ? OP_set_arg0 : OP_put_arg0);
            if (arg >= info->arg_count || sp < 1 || v[sp - 1].type != WHALE_T_NUM)
                return 0;
            dbuf_printf(out, "    a%d = %s;\n", arg, v[sp - 1].text);
            sp -= !keep;
        } else if (op == OP_neg || op == OP_plus || op == OP_inc || op == OP_dec ||
                   op == OP_post_inc || op == OP_post_dec || op == OP_dup) {
            int push = op == OP_post_inc || op == OP_post_dec || op == OP_dup;
            const char *suffix = (op == OP_inc || op == OP_post_inc) ? " + 1.0" :
                                 (op == OP_dec || op == OP_post_dec) ? " - 1.0" : "";
            if (sp < 1 || sp + push > info->stack_size || v[sp - 1].type != WHALE_T_NUM)
                return 0;
            dbuf_printf(out, "    v%d = %s(%s)%s;\n", sp + push - 1,
                        op == OP_neg ? "-" : "", v[sp - 1].text, suffix);
            sp += push;
            whale_numeric_temp(v, sp - 1, WHALE_T_NUM);
        } else if (op == OP_drop) {
            if (!sp || v[--sp].type == WHALE_T_SELF)
                return 0;
        } else if (whale_numeric_binding(op)) {
            if (sp >= info->stack_size)
                return 0;
            v[sp++].type = WHALE_T_SELF;
        } else if ((n = whale_call_argc_at(pc, len, pos, &is_ctor)) >= 0) {
            if (is_ctor || n != info->arg_count || sp <= n ||
                v[sp - n - 1].type != WHALE_T_SELF)
                return 0;
            sp -= n;
            dbuf_printf(out, "    v%d = whale_numeric_%u(", sp - 1, index);
            for (int i = 0; i < n; i++) {
                if (v[sp + i].type != WHALE_T_NUM)
                    return 0;
                dbuf_printf(out, "%s, ", v[sp + i].text);
            }
            dbuf_putstr(out, "deopt, fuel, depth + 1");
            if (n == 1)
                dbuf_putstr(out, ", memo, seen");
            dbuf_putstr(out, ");\n    if (*deopt) return 0;\n");
            whale_numeric_temp(v, sp - 1, WHALE_T_NUM);
            if (op != OP_tail_call)
                continue;
            goto return_value;
        } else if ((target = whale_numeric_jump(pc, pos, size)) >= 0) {
            if (op == OP_if_true || op == OP_if_true8 ||
                op == OP_if_false || op == OP_if_false8) {
                int positive = op == OP_if_true || op == OP_if_true8;
                if (sp != 1 || v[0].type == WHALE_T_SELF)
                    return 0;
                /* ToBoolean(NaN) is false, unlike a C double condition. */
                if (v[0].type == WHALE_T_BOOL)
                    dbuf_printf(out, "    if (%s%s) ", positive ? "" : "!", v[0].text);
                else
                    dbuf_printf(out, "    if (%s(%s != 0.0 && %s == %s)) ", positive ? "" : "!",
                                v[0].text, v[0].text, v[0].text);
                sp = 0;
            } else {
                if (sp)
                    return 0;
                dbuf_putstr(out, "    ");
            }
            if (target <= pos)
                dbuf_printf(out, "{ if (!--*fuel) { *deopt = 1; return 0; } goto L%d; }\n", target);
            else
                dbuf_printf(out, "goto L%d;\n", target);
        } else if (op == OP_return) {
        return_value:
            if (sp != 1 || v[0].type == WHALE_T_SELF)
                return 0;
            if (v[0].type == WHALE_T_BOOL) {
                if (recursive)
                    return 0;
                dbuf_putstr(out, "    *deopt = -2;\n");
            }
            if (recursive && info->arg_count == 1)
                dbuf_printf(out, "    if (key) { memo[key] = %s; seen[key] = 1; }\n", v[0].text);
            dbuf_printf(out, "    return %s;\n", v[0].text);
            sp = 0;
        } else if (op == OP_return_undef) {
            if (recursive)
                return 0;
            /* The peephole optimizer elides drops before return_undef. */
            while (sp) {
                if (v[--sp].type == WHALE_T_SELF)
                    return 0;
                dbuf_printf(out, "    (void)%s;\n", v[sp].text);
            }
            dbuf_putstr(out, "    *deopt = -1;\n    return 0;\n");
        } else {
            return 0;
        }
    }
    return sp == 0;
}

static void *whale_numeric_realloc(void *ctx, void *ptr, size_t size)
{
    return js_realloc(ctx, ptr, size);
}

static int whale_numeric_render(JSContext *ctx, const JSWhaleFuncInfo *info,
                                unsigned index, char **source, int *guard_pc)
{
    WhaleNumericFlow flow = { .guard_pc = -1 };
    DynBuf buf;
    int argc = info->arg_count;
    if (!whale_numeric_scan(info, &flow))
        return 0;
    int recursive = flow.guard_pc >= 0;
    dbuf_init2(&buf, ctx, whale_numeric_realloc);
    dbuf_printf(&buf, "static double whale_numeric_%u(", index);
    for (int i = 0; i < argc; i++)
        dbuf_printf(&buf, "double a%d, ", i);
    dbuf_putstr(&buf, "int *deopt");
    if (recursive || flow.has_loop)
        dbuf_putstr(&buf, ", unsigned *fuel");
    if (recursive) {
        dbuf_putstr(&buf, ", unsigned depth");
        if (argc == 1)
            dbuf_putstr(&buf, ", double *memo, unsigned char *seen");
    }
    dbuf_putstr(&buf, ") {\n");
    if (recursive) {
        dbuf_putstr(&buf, "    if (depth >= 64 || !--*fuel) { *deopt = 1; return 0; }\n");
        if (argc == 1) {
            /* Test the range before converting. Excluding zero preserves
               the observable distinction between +0 and -0. */
            dbuf_putstr(&buf, "    int key = a0 >= 1.0 && a0 < 64.0 && a0 == (int)a0 ? (int)a0 : 0;\n"
                              "    if (key && seen[key]) return memo[key];\n");
        }
    }
    if (info->var_count)
        dbuf_putstr(&buf, "    unsigned initialized = 0;\n");
    for (int i = 0; i < info->var_count; i++)
        dbuf_printf(&buf, "    double l%d;\n", i);
    for (int i = 0; i < info->stack_size; i++)
        dbuf_printf(&buf, "    double v%d;\n", i);
    if (!whale_numeric_body(&buf, info, &flow, index)) {
        int result = buf.error ? -1 : 0;
        dbuf_free(&buf);
        return result;
    }
    dbuf_printf(&buf, "}\nstatic double whale_core_%u(void *ctx, JSValue *argv, double *a, "
                "int *deopt, JSValue *ret, void *refs) {\n", index);
    if (recursive || flow.has_loop)
        dbuf_putstr(&buf, "    unsigned fuel = 16777216;\n");
    if (recursive && argc == 1)
        dbuf_putstr(&buf, "    double memo[64];\n    unsigned char seen[64] = {0};\n");
    dbuf_printf(&buf, "    return whale_numeric_%u(", index);
    for (int i = 0; i < argc; i++)
        dbuf_printf(&buf, "a[%d], ", i);
    dbuf_putstr(&buf, "deopt");
    if (recursive || flow.has_loop)
        dbuf_putstr(&buf, ", &fuel");
    if (recursive)
        dbuf_putstr(&buf, argc == 1 ? ", 0, memo, seen" : ", 0");
    dbuf_putstr(&buf, ");\n}\n");
    dbuf_putc(&buf, 0);
    if (buf.error) {
        dbuf_free(&buf);
        return -1;
    }
    /* Retain a relocation site for a global, and encode the slot itself
       for a captured binding. The runtime need not decode an instruction. */
    *guard_pc = flow.guard_pc;
    if (recursive && info->byte_code[flow.guard_pc] != OP_get_var) {
        const uint8_t *read = info->byte_code + flow.guard_pc;
        int slot = *read >= OP_get_var_ref0 && *read <= OP_get_var_ref3 ?
                   *read - OP_get_var_ref0 : (int)whale_get_u16(read + 1);
        *guard_pc = -2 - slot;
    }
    *source = (char *)buf.buf;
    return 1;
}
