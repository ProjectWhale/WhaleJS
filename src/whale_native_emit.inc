/* Static temporaries are numbered by QuickJS's verified incoming stack
   depths. At joins the same number always denotes the same live value. */
static void whale_emit_copy(DynBuf *out, int dst, const char *src)
{
    dbuf_printf(out, "    v[%d] = %s;\n"
                 "    if (IS_REF(v[%d])) whale_retain(&v[%d]);\n", dst, src, dst, dst);
}

static void whale_emit_error(DynBuf *out, int next, int depth)
{
    dbuf_printf(out, " return whale_raise(f, %d, %d);\n", next, depth);
}

static const char *const whale_binary_token[OP_COUNT] = {
    [OP_add] = "+", [OP_sub] = "-", [OP_mul] = "*", [OP_div] = "/",
    [OP_lt] = "<", [OP_lte] = "<=", [OP_gt] = ">", [OP_gte] = ">=",
    [OP_eq] = "==", [OP_neq] = "!=", [OP_strict_eq] = "==", [OP_strict_neq] = "!=",
};

static void whale_emit_binary(DynBuf *out, int op, int next, int depth)
{
    int a = depth - 2, b = depth - 1;
    const char *token = whale_binary_token[op];
    bool compare = op != OP_add && op != OP_sub && op != OP_mul && op != OP_div;
    /* Preserve -0 and non-int32 results, including overflow. Float values
       are kept as doubles. On 32-bit targets let QuickJS box the result. */
    dbuf_putstr(out, "#if !defined(__i386__) && !defined(_M_IX86) && __SIZEOF_POINTER__ != 4\n");
    dbuf_printf(out, "    if ((v[%d].tag == T_INT || v[%d].tag == T_DOUBLE) &&\n"
                 "        (v[%d].tag == T_INT || v[%d].tag == T_DOUBLE)) {\n"
                 "        double a = v[%d].tag == T_INT ? v[%d].u.int32 : v[%d].u.float64;\n"
                 "        double b = v[%d].tag == T_INT ? v[%d].u.int32 : v[%d].u.float64;\n",
            a, a, b, b, a, a, a, b, b, b);
    dbuf_printf(out, "        v[%d].u.%s = a %s b;\n"
                 "        v[%d].tag = %s;\n"
                 "    } else\n#endif\n", a, compare ? "int32" : "float64", token,
            a, compare ? "T_BOOL" : "T_DOUBLE");
    dbuf_printf(out, "    if (whale_js_%s(f, &v[%d], %d))", whale_op_names[op], a, next);
    whale_emit_error(out, next, depth);
}

/* All calls here consume the original slots directly. No opcode, PC
   dispatch, or per-instruction stack pointer update in the generated C. */
static bool whale_emit_direct(DynBuf *out, int op, WhaleOperand x, int pos, int d, int after)
{
    int next = pos + x.size, n = (int)x.imm;
    const char *tag = "T_INT";
    char src[64];
    if (whale_binary_token[op]) {
        whale_emit_binary(out, op, next, d);
        return true;
    }
    switch (op) {
    case OP_nop:
        break;
    case OP_push_atom_value:
        dbuf_printf(out, "    if (whale_literal(f, &v[%d], %d))", d, pos);
        whale_emit_error(out, next, d);
        break;
    case OP_object:
        dbuf_printf(out, "    if (whale_object(f, &v[%d]))", d);
        whale_emit_error(out, next, d);
        break;
    case OP_array_from:
        dbuf_printf(out, "    if (whale_array(f, &v[%d], %d))", d - n, n);
        whale_emit_error(out, next, d - n);
        break;
    case OP_get_array_el: case OP_get_array_el2:
        dbuf_printf(out, "    if (whale_element(f, &v[%d], %d, %d))",
                d - 2, next, op == OP_get_array_el2);
        whale_emit_error(out, next, d - 1 + (op == OP_get_array_el2));
        break;
    case OP_put_array_el:
        dbuf_printf(out, "    if (whale_set_element(f, &v[%d], %d))", d - 3, next);
        whale_emit_error(out, next, d - 3);
        break;
    case OP_get_length:
        dbuf_printf(out, "    if (whale_length(f, &v[%d], %d))", d - 1, next);
        whale_emit_error(out, next, d);
        break;
    case OP_define_method:
        if (x.imm & 3)
            return false; /* getters/setters */
        dbuf_printf(out, "    if (whale_method(f, &v[%d], %d, %d))", d - 2, pos, !!(x.imm & 4));
        whale_emit_error(out, next, d - 1);
        break;
    case OP_call_constructor:
        dbuf_printf(out, "    if (whale_construct(f, &v[%d], %d, %d))", d - n - 2, n, next);
        whale_emit_error(out, next, d);
        break;
    case OP_throw:
        dbuf_printf(out, "    return whale_throw_value(f, &v[%d], %d, %d);\n", d - 1, next, d - 1);
        break;
    case OP_mod: case OP_shr: case OP_or: case OP_xor: case OP_and: case OP_instanceof:
        dbuf_printf(out, "    if (whale_js_%s(f, &v[%d], %d))", whale_op_names[op], d - 2, next);
        whale_emit_error(out, next, d);
        break;
    case OP_neg: case OP_inc: case OP_dec: case OP_post_inc: case OP_post_dec:
        dbuf_printf(out, "    if (whale_js_%s(f, &v[%d], %d))", whale_op_names[op], d - 1, next);
        whale_emit_error(out, next, d);
        break;
    case OP_lnot:
        dbuf_printf(out, "    v[%d].u.int32 = !whale_truth(f, &v[%d]); v[%d].tag = T_BOOL;\n",
                d - 1, d - 1, d - 1);
        break;
    case OP_for_of_start: case OP_for_await_of_start:
        dbuf_printf(out, "    if (whale_iterate(f, &v[%d], %d, %d))",
                d - 1, next, op == OP_for_await_of_start);
        whale_emit_error(out, next, d);
        dbuf_printf(out, "    v[%d].u.int32 = 0; v[%d].tag = T_CATCH;\n", d + 1, d + 1);
        break;
    case OP_for_of_next:
        dbuf_printf(out, "    if (whale_advance(f, &v[%d], %d, %d))", d, next, -3 - n);
        whale_emit_error(out, next, d);
        break;
    case OP_iterator_close:
        dbuf_printf(out, "    whale_release(f, &v[%d]);\n"
                     "    if (whale_close_iterator(f, &v[%d], %d))", d - 2, d - 3, next);
        whale_emit_error(out, next, d - 2);
        break;
    case OP_catch:
        dbuf_printf(out, "    v[%d].u.int32 = %d; v[%d].tag = T_CATCH;\n", d, (int)x.target, d);
        break;
    case OP_nip_catch:
        if (after < 1 || after >= d)
            return false;
        /* QuickJS has already proved the enclosing catch depth. */
        if (d > after + 1)
            dbuf_printf(out, "    for (int i = %d; i >= %d; --i) whale_release(f, &v[i]);\n",
                    d - 2, after);
        dbuf_printf(out, "    v[%d] = v[%d];\n", after - 1, d - 1);
        break;
    case OP_gosub:
        dbuf_printf(out, "    v[%d].u.int32 = %d; v[%d].tag = T_INT;\n"
                     "    goto L%d;\n", d, next, d, (int)x.target);
        break;
    case OP_ret:
        dbuf_printf(out, "    continuation = v[%d].u.int32;\n    goto resume;\n", d - 1);
        break;
    case OP_push_minus1: case OP_push_0: case OP_push_1: case OP_push_2:
    case OP_push_3: case OP_push_4: case OP_push_5: case OP_push_6: case OP_push_7:
        n = op - OP_push_0;
        goto constant;
    case OP_undefined: case OP_null: case OP_push_true: case OP_push_false:
        tag = op == OP_undefined ? "T_UNDEFINED" : op == OP_null ? "T_NULL" : "T_BOOL";
        n = op == OP_push_true;
        goto constant;
    case OP_push_i8: case OP_push_i16: case OP_push_i32:
        if (op == OP_push_i8) n = (int8_t)n;
        if (op == OP_push_i16) n = (int16_t)n;
    constant:
        dbuf_printf(out, "    v[%d].u.int32 = %d; v[%d].tag = %s;\n", d, n, d, tag);
        break;
    case OP_get_loc0_loc1:
        whale_emit_copy(out, d, "local[0]");
        whale_emit_copy(out, d + 1, "local[1]");
        break;
    case OP_dup:
        snprintf(src, sizeof(src), "v[%d]", d - 1);
        whale_emit_copy(out, d, src);
        break;
    case OP_drop:
        dbuf_printf(out, "    if (IS_REF(v[%d])) whale_release(f, &v[%d]);\n", d - 1, d - 1);
        break;
    case OP_push_const: case OP_push_const8:
        snprintf(src, sizeof(src), "pool[%u]", x.imm);
        whale_emit_copy(out, d, src);
        break;
    case OP_set_loc_uninitialized:
        dbuf_printf(out, "    whale_assign(f, &local[%d], 0, 0);\n", n);
        break;
    case OP_get_loc_check: case OP_put_loc_check:
    case OP_get_var_ref_check: case OP_put_var_ref_check: {
        bool captured = op == OP_get_var_ref_check || op == OP_put_var_ref_check;
        if (captured)
            dbuf_printf(out, "    ref = whale_capture(f, %d);\n", n);
        else
            dbuf_printf(out, "    ref = &local[%d];\n", n);
        dbuf_printf(out, "    if (ref->tag == T_UNINITIALIZED && whale_tdz(f, %d, %d))", n, captured);
        whale_emit_error(out, next, d);
        if (op == OP_get_loc_check || op == OP_get_var_ref_check)
            whale_emit_copy(out, d, "*ref");
        else
            dbuf_printf(out, "    whale_assign(f, ref, &v[%d], 0);\n", d - 1);
        break;
    }
#define WHALE_CELLS(operation)                                              \
    case OP_##operation##0: case OP_##operation##1:                         \
    case OP_##operation##2: case OP_##operation##3:                         \
        n = op - OP_##operation##0;                                         \
        /* fall through */                                                  \
    case OP_##operation
    WHALE_CELLS(get_loc): case OP_get_loc8:
        snprintf(src, sizeof(src), "local[%d]", n);
        whale_emit_copy(out, d, src);
        break;
    WHALE_CELLS(get_arg):
        snprintf(src, sizeof(src), "args[%d]", n);
        whale_emit_copy(out, d, src);
        break;
    WHALE_CELLS(get_var_ref):
        dbuf_printf(out, "    ref = whale_capture(f, %d);\n", n);
        whale_emit_copy(out, d, "*ref");
        break;
    WHALE_CELLS(put_loc): case OP_put_loc8:
        dbuf_printf(out, "    whale_assign(f, &local[%d], &v[%d], 0);\n", n, d - 1);
        break;
    WHALE_CELLS(set_loc): case OP_set_loc8:
        dbuf_printf(out, "    whale_assign(f, &local[%d], &v[%d], 1);\n", n, d - 1);
        break;
    WHALE_CELLS(put_arg):
        dbuf_printf(out, "    whale_assign(f, &args[%d], &v[%d], 0);\n", n, d - 1);
        break;
    WHALE_CELLS(set_arg):
        dbuf_printf(out, "    whale_assign(f, &args[%d], &v[%d], 1);\n", n, d - 1);
        break;
    WHALE_CELLS(put_var_ref):
        dbuf_printf(out, "    whale_assign(f, whale_capture(f, %d), &v[%d], 0);\n", n, d - 1);
        break;
    WHALE_CELLS(set_var_ref):
        dbuf_printf(out, "    whale_assign(f, whale_capture(f, %d), &v[%d], 1);\n", n, d - 1);
        break;
#undef WHALE_CELLS
    case OP_push_this:
        dbuf_printf(out, "    if (whale_this(f, &v[%d]))", d);
        whale_emit_error(out, next, d);
        break;
    case OP_fclosure: case OP_fclosure8:
        dbuf_printf(out, "    if (whale_closure(f, &v[%d], %u))", d, x.imm);
        whale_emit_error(out, next, d);
        break;
    case OP_check_define_var: case OP_define_var:
        dbuf_printf(out, "    if (whale_%s(f, %d, %u))",
                op == OP_define_var ? "declare" : "check_declaration", pos, x.imm);
        whale_emit_error(out, next, d);
        break;
    case OP_define_func:
        dbuf_printf(out, "    if (whale_declare_function(f, &v[%d], %d, %u))", d - 1, pos, x.imm);
        whale_emit_error(out, next, d);
        break;
    case OP_get_var: case OP_get_var_undef:
        dbuf_printf(out, "    if (whale_global(f, &v[%d], %d, %d))", d, pos, op == OP_get_var);
        whale_emit_error(out, next, d);
        break;
    case OP_put_var: case OP_put_var_init:
        dbuf_printf(out, "    if (whale_set_global(f, &v[%d], %d, %d))",
                d - 1, pos, op == OP_put_var_init);
        whale_emit_error(out, next, d - 1);
        break;
    case OP_get_field: case OP_get_field2:
        dbuf_printf(out, "    if (whale_property(f, &v[%d], %d, %d))",
                d - 1, pos, op == OP_get_field2);
        whale_emit_error(out, next, d);
        break;
    case OP_put_field: case OP_define_field:
        dbuf_printf(out, "    if (whale_store_property(f, &v[%d], %d, %d))",
                d - 2, pos, op == OP_define_field);
        whale_emit_error(out, next, d - 2 + (op == OP_define_field));
        break;
    case OP_call0: case OP_call1: case OP_call2: case OP_call3:
        n = op - OP_call0;
        /* fall through */
    case OP_call: case OP_tail_call: case OP_call_method: case OP_tail_call_method: {
        bool method = op == OP_call_method || op == OP_tail_call_method;
        int base = d - n - 1 - method;
        dbuf_printf(out, "    if (whale_js_call(f, &v[%d], %d, %d, %d))",
                base, n, method, next);
        whale_emit_error(out, next, d);
        if (op == OP_tail_call || op == OP_tail_call_method)
            dbuf_printf(out, "    return whale_finish(f, %d, %d, &v[%d], 0);\n", next, base, base);
        break;
    }
    case OP_goto: case OP_goto8: case OP_goto16:
        dbuf_putstr(out, "    if (whale_poll(f))");
        whale_emit_error(out, (int)x.target, d);
        dbuf_printf(out, "    goto L%d;\n", (int)x.target);
        break;
    case OP_if_true: case OP_if_true8: case OP_if_false: case OP_if_false8:
        dbuf_printf(out, "    condition = %swhale_truth(f, &v[%d]);\n"
                     "    if (whale_poll(f)) return whale_raise(f, condition ? %d : %d, %d);\n"
                     "    if (condition) goto L%d;\n",
                op == OP_if_false || op == OP_if_false8 ? "!" : "",
                d - 1, (int)x.target, next, d - 1, (int)x.target);
        break;
    case OP_return:
        dbuf_printf(out, "    return whale_finish(f, %d, %d, &v[%d], 0);\n", next, d - 1, d - 1);
        break;
    case OP_return_undef: case OP_return_async:
        dbuf_printf(out, "    return whale_finish(f, %d, %d, 0, %d);\n",
                next, d, op == OP_return_async);
        break;
    default:
        return false;
    }
    return true;
}
