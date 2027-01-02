/* Offline lowering. Decode once on the compiler host. Generated calls name
   individual C operations and do not take an opcode or a bytecode pointer. */
static const char *const whale_op_names[OP_COUNT] = {
#define DEF(id, size, n_pop, n_push, fmt) [OP_##id] = #id,
#define def(id, size, n_pop, n_push, fmt)
#include "quickjs-opcode.h"
#undef def
#undef DEF
};

enum {
    WHALE_PC_INSTRUCTION = 1,
    WHALE_PC_LABEL = 2,
    WHALE_PC_RESUME = 4,
};

typedef struct {
    unsigned imm, extra;
    int64_t target;
    int size;
} WhaleOperand;

/* Atoms vary with the destination runtime's intern table. Their slots in
   the serialized metadata get relocated by JS_ReadObject. All other
   operands are constants in the native translation unit. */
static WhaleOperand whale_decode_operand(const uint8_t *code, int pos)
{
    const JSOpCode *oi = &short_opcode_info(code[pos]);
    const uint8_t *p = code + pos + 1;
    WhaleOperand x = { .size = oi->size, .target = -1 };
    switch (oi->fmt) {
    case OP_FMT_atom:
        break;
    case OP_FMT_atom_u8:
        x.imm = p[4];
        break;
    case OP_FMT_atom_u16:
        x.imm = get_u16(p + 4);
        break;
    case OP_FMT_npop_u16:
        x.imm = get_u16(p);
        x.extra = get_u16(p + 2);
        break;
    case OP_FMT_atom_label_u8:
        x.imm = get_u32(p + 4);
        x.extra = p[8];
        x.target = (int64_t)pos + 5 + (int32_t)x.imm;
        break;
    case OP_FMT_label:
        x.imm = get_u32(p);
        x.target = (int64_t)pos + 1 + (int32_t)x.imm;
        break;
    case OP_FMT_label16:
        x.imm = get_u16(p);
        x.target = (int64_t)pos + 1 + (int16_t)x.imm;
        break;
    case OP_FMT_label8:
        x.imm = p[0];
        x.target = (int64_t)pos + 1 + (int8_t)x.imm;
        break;
    default:
        switch (oi->size) {
        case 2: x.imm = p[0]; break;
        case 3: x.imm = get_u16(p); break;
        case 5: x.imm = get_u32(p); break;
        }
        break;
    }
    return x;
}

#include "whale_native_emit.inc"

int JS_WhaleRenderConservative(JSContext *ctx, const JSWhaleFuncInfo *info,
                                unsigned index, DynBuf *out)
{
    const uint8_t *code = info->byte_code;
    int len = info->byte_code_len;
    bool used[OP_COUNT] = { 0 }, resume = false;
    uint8_t *marks;
    int pos, result = 0;

    if (info->native_only || len <= 0 || !code)
        return 0;
    marks = js_mallocz(ctx, (size_t)len);
    if (!marks)
        return -1;
    /* Reject an unsupported function before emitting any part of its body.
       This also identifies exactly the continuation points at which a
       handler, generator, await or finally return may enter the CFG. */
    for (pos = 0; pos < len; ) {
        int op = code[pos];
        if (op == OP_invalid || op >= OP_COUNT || !whale_op_names[op])
            goto finish;
        const JSOpCode *oi = &short_opcode_info(op);
        if (!oi->size || oi->size > len - pos)
            goto finish;
        WhaleOperand x = whale_decode_operand(code, pos);
        used[op] = true;
        marks[pos] |= WHALE_PC_INSTRUCTION;
        if (oi->fmt == OP_FMT_label || oi->fmt == OP_FMT_label8 ||
            oi->fmt == OP_FMT_label16 || oi->fmt == OP_FMT_atom_label_u8) {
            if (x.target < 0 || x.target >= len)
                goto finish;
            marks[x.target] |= WHALE_PC_LABEL;
            if (op == OP_catch) {
                marks[x.target] |= WHALE_PC_RESUME;
                resume = true;
            }
        }
        pos += x.size;
        switch (op) {
        case OP_gosub: case OP_initial_yield: case OP_await:
        case OP_yield: case OP_yield_star: case OP_async_yield_star:
            if (pos >= len)
                goto finish;
            marks[pos] |= WHALE_PC_LABEL | WHALE_PC_RESUME;
            resume = true;
            break;
        case OP_ret:
            resume = true;
            break;
        }
    }
    for (pos = 0; pos < len; pos++) {
        if (marks[pos] && !(marks[pos] & WHALE_PC_INSTRUCTION))
            goto finish;
    }

    dbuf_printf(out, "static int whale_safe_%u(void *f) {\n", index);
    dbuf_putstr(out, "    extern unsigned whale_safe_position(void *);\n"
          "    extern int whale_safe_invalid(void *);\n"
          "    int status, condition;\n"
          "    void *slots[4];\n"
          "    whale_slots(f, slots);\n"
          "    Cell *v = slots[0], *args = slots[1], *local = slots[2], *pool = slots[3], *ref;\n");
    if (resume) {
        dbuf_putstr(out, "    unsigned continuation = whale_safe_position(f);\n");
        if (used[OP_ret])
            dbuf_putstr(out, "resume:\n");
        dbuf_putstr(out, "    switch (continuation) {\n    case 0: break;\n");
        for (pos = 1; pos < len; pos++) {
            if (marks[pos] & WHALE_PC_RESUME)
                dbuf_printf(out, "    case %d: goto L%d;\n", pos, pos);
        }
        dbuf_putstr(out, "    default: return whale_safe_invalid(f);\n    }\n");
    }
    for (pos = 0; pos < len; ) {
        int op = code[pos];
        WhaleOperand x = whale_decode_operand(code, pos);
        if (marks[pos] & WHALE_PC_LABEL)
            dbuf_printf(out, "L%d:\n", pos);
        int depth = info->stack_level && pos < info->stack_level_len
                  ? info->stack_level[pos] : UINT16_MAX;
        if (depth != UINT16_MAX) {
            int after = pos + x.size < info->stack_level_len
                      ? info->stack_level[pos + x.size] : UINT16_MAX;
            if (whale_emit_direct(out, op, x, pos, depth, after)) {
                pos += x.size;
                continue;
            }
            dbuf_printf(out, "    whale_live(f, %d);\n", depth);
        }
        /* Complex language primitives still share the engine's C bodies,
           e.g. iterator closing, eval or the generator suspension protocol. */
        dbuf_printf(out, "    { extern int whale_op_%s(void *, unsigned, unsigned, unsigned);\n"
                     "      status = whale_op_%s(f, %d, %uu, %uu);\n"
                     "      if (status) return status; }\n",
                whale_op_names[op], whale_op_names[op], pos, x.imm, x.extra);
        if (op == OP_ret) {
            dbuf_putstr(out, "    continuation = whale_safe_position(f);\n    goto resume;\n");
        } else if (op == OP_goto || op == OP_goto8 || op == OP_goto16 ||
                   op == OP_gosub) {
            dbuf_printf(out, "    goto L%d;\n", (int)x.target);
        } else if (x.target >= 0 && op != OP_catch) {
            dbuf_printf(out, "    if (whale_safe_position(f) == %d) goto L%d;\n",
                    (int)x.target, (int)x.target);
        }
        pos += x.size;
    }
    dbuf_putstr(out, "    return whale_safe_invalid(f);\n}\n");
    if (dbuf_error(out)) {
        JS_ThrowInternalError(ctx, "cannot write conservative AOT function");
        result = -1;
    } else {
        result = 1;
    }
finish:
    js_free(ctx, marks);
    return result;
}
