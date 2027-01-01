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

int JS_WhaleRenderConservative(JSContext *ctx, const JSWhaleFuncInfo *info,
                                unsigned index, FILE *out)
{
    const uint8_t *code = info->byte_code;
    int len = info->byte_code_len;
    bool used[OP_COUNT] = { 0 }, resume = false;
    uint8_t *marks;
    int pos, result = 0;

    if (len <= 0 || !code)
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

    fprintf(out, "static int whale_safe_%u(void *f) {\n", index);
    fputs("    extern unsigned whale_safe_position(void *);\n"
          "    extern int whale_safe_invalid(void *);\n"
          "    int status;\n", out);
    for (int op = 1; op < OP_COUNT; op++) {
        if (used[op])
            fprintf(out, "    extern int whale_op_%s(void *, unsigned, unsigned, unsigned);\n",
                    whale_op_names[op]);
    }
    if (resume) {
        if (used[OP_ret])
            fputs("resume:\n", out);
        fputs("    switch (whale_safe_position(f)) {\n    case 0: break;\n", out);
        for (pos = 1; pos < len; pos++) {
            if (marks[pos] & WHALE_PC_RESUME)
                fprintf(out, "    case %d: goto L%d;\n", pos, pos);
        }
        fputs("    default: return whale_safe_invalid(f);\n    }\n", out);
    }
    for (pos = 0; pos < len; ) {
        int op = code[pos];
        WhaleOperand x = whale_decode_operand(code, pos);
        if (marks[pos] & WHALE_PC_LABEL)
            fprintf(out, "L%d:\n", pos);
        fprintf(out, "    status = whale_op_%s(f, %d, %uu, %uu);\n"
                     "    if (status) return status;\n",
                whale_op_names[op], pos, x.imm, x.extra);
        if (op == OP_ret) {
            fputs("    goto resume;\n", out);
        } else if (op == OP_goto || op == OP_goto8 || op == OP_goto16 ||
                   op == OP_gosub) {
            fprintf(out, "    goto L%d;\n", (int)x.target);
        } else if (x.target >= 0 && op != OP_catch) {
            fprintf(out, "    if (whale_safe_position(f) == %d) goto L%d;\n",
                    (int)x.target, (int)x.target);
        }
        pos += x.size;
    }
    fputs("    return whale_safe_invalid(f);\n}\n", out);
    if (ferror(out)) {
        JS_ThrowInternalError(ctx, "cannot write conservative AOT function");
        result = -1;
    } else {
        result = 1;
    }
finish:
    js_free(ctx, marks);
    return result;
}
