/*
 * QuickJS Javascript Engine
 *
 * Copyright (c) 2017-2026 Fabrice Bellard
 * Copyright (c) 2017-2025 Charlie Gordon
 * Copyright (c) 2023-2026 Ben Noordhuis
 * Copyright (c) 2023-2026 Saúl Ibarra Corretgé
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

/* Shared QuickJS opcode bodies. WHALE_BEGIN/END delimit one native
   operation or a family with shared labels. The interpreter uses the same
   CASE and BREAK control flow as upstream. WHALE_IMM and WHALE_EXTRA are
   constants in offline code. Atom operands are relocated at load time. */
        WHALE_BEGIN(push_i32)
        CASE(OP_push_i32):
            *sp++ = js_int32((int32_t)WHALE_IMM(get_u32(pc)));
            pc += 4;
            BREAK;
        WHALE_END(push_i32)

        WHALE_BEGIN(push_bigint_i32)
        CASE(OP_push_bigint_i32):
            *sp++ = __JS_NewShortBigInt(ctx, (int)WHALE_IMM(get_u32(pc)));
            pc += 4;
            BREAK;
        WHALE_END(push_bigint_i32)

        WHALE_BEGIN(push_const)
        CASE(OP_push_const):
            *sp++ = js_dup(b->cpool[WHALE_IMM(get_u32(pc))]);
            pc += 4;
            BREAK;
        WHALE_END(push_const)

        WHALE_BEGIN(push_minus1)
        CASE(OP_push_minus1):
        CASE(OP_push_0):
        CASE(OP_push_1):
        CASE(OP_push_2):
        CASE(OP_push_3):
        CASE(OP_push_4):
        CASE(OP_push_5):
        CASE(OP_push_6):
        CASE(OP_push_7):
            *sp++ = js_int32(opcode - OP_push_0);
            BREAK;
        WHALE_END(push_minus1)
        WHALE_ALIAS(push_0, push_minus1)
        WHALE_ALIAS(push_1, push_minus1)
        WHALE_ALIAS(push_2, push_minus1)
        WHALE_ALIAS(push_3, push_minus1)
        WHALE_ALIAS(push_4, push_minus1)
        WHALE_ALIAS(push_5, push_minus1)
        WHALE_ALIAS(push_6, push_minus1)
        WHALE_ALIAS(push_7, push_minus1)

        WHALE_BEGIN(push_i8)
        CASE(OP_push_i8):
            *sp++ = js_int32((int8_t)WHALE_IMM(get_i8(pc)));
            pc += 1;
            BREAK;
        WHALE_END(push_i8)

        WHALE_BEGIN(push_i16)
        CASE(OP_push_i16):
            *sp++ = js_int32((int16_t)WHALE_IMM(get_i16(pc)));
            pc += 2;
            BREAK;
        WHALE_END(push_i16)

        WHALE_BEGIN(push_const8)
        CASE(OP_push_const8):
            *sp++ = js_dup(b->cpool[WHALE_READ8()]);
            BREAK;
        WHALE_END(push_const8)

        WHALE_BEGIN(fclosure8)
        CASE(OP_fclosure8):
            *sp++ = js_closure(ctx, js_dup(b->cpool[WHALE_READ8()]), var_refs, sf);
            if (unlikely(JS_IsException(sp[-1])))
                goto exception;
            BREAK;
        WHALE_END(fclosure8)

        WHALE_BEGIN(push_empty_string)
        CASE(OP_push_empty_string):
            *sp++ = js_empty_string(rt);
            BREAK;
        WHALE_END(push_empty_string)

        WHALE_BEGIN(get_length)
        CASE(OP_get_length):
            {
                JSValue val, obj;
                JSAtom atom;
                JSObject *p;
                JSProperty *pr;
                JSShapeProperty *prs;

                atom = JS_ATOM_length;

                obj = sp[-1];
                if (likely(JS_VALUE_GET_TAG(obj) == JS_TAG_OBJECT)) {
                    p = JS_VALUE_GET_OBJ(obj);
                    /* WhaleJS: only while this function is being profiled, which is
                       the last few calls before it is compiled. pc has already moved
                       past the atom operand, so pc - 4 is the site's offset - the
                       same key the generator uses. */
                    if (unlikely(b->whale_prof_on))
                        whale_prof_record(rt, b, (uint32_t)(pc - 4 - b->byte_code_buf), p->shape);
                    for(;;) {
                        prs = find_own_property(&pr, p, atom);
                        if (prs) {
                            /* found */
                            if (unlikely(prs->flags & JS_PROP_TMASK))
                                goto get_length_slow_path;
                            val = js_dup(pr->u.value);
                            break;
                        }
                        if (unlikely(p->is_exotic)) {
                            obj = JS_MKPTR(JS_TAG_OBJECT, p);
                            goto get_length_slow_path;
                        }
                        p = p->shape->proto;
                        if (!p) {
                            val = JS_UNDEFINED;
                            break;
                        }
                    }
                } else {
                get_length_slow_path:
                    sf->cur_pc = pc;
                    val = JS_GetPropertyInternal(ctx, obj, atom, sp[-1], false);
                    if (unlikely(JS_IsException(val)))
                        goto exception;
                }
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = val;
            }
            BREAK;
        WHALE_END(get_length)

        WHALE_BEGIN(push_atom_value)
        CASE(OP_push_atom_value):
            *sp++ = JS_AtomToValue(ctx, get_u32(pc));
            pc += 4;
            BREAK;
        WHALE_END(push_atom_value)

        WHALE_BEGIN(undefined)
        CASE(OP_undefined):
            *sp++ = JS_UNDEFINED;
            BREAK;
        WHALE_END(undefined)

        WHALE_BEGIN(null)
        CASE(OP_null):
            *sp++ = JS_NULL;
            BREAK;
        WHALE_END(null)

        WHALE_BEGIN(push_this)
        CASE(OP_push_this):
            /* OP_push_this is only called at the start of a function */
            {
                JSValue val;
                if (!b->is_strict_mode) {
                    uint32_t tag = JS_VALUE_GET_TAG(this_obj);
                    if (likely(tag == JS_TAG_OBJECT))
                        goto normal_this;
                    if (tag == JS_TAG_NULL || tag == JS_TAG_UNDEFINED) {
                        val = js_dup(ctx->global_obj);
                    } else {
                        val = JS_ToObject(ctx, this_obj);
                        if (JS_IsException(val))
                            goto exception;
                    }
                } else {
                normal_this:
                    val = js_dup(this_obj);
                }
                *sp++ = val;
            }
            BREAK;
        WHALE_END(push_this)

        WHALE_BEGIN(push_false)
        CASE(OP_push_false):
            *sp++ = JS_FALSE;
            BREAK;
        WHALE_END(push_false)

        WHALE_BEGIN(push_true)
        CASE(OP_push_true):
            *sp++ = JS_TRUE;
            BREAK;
        WHALE_END(push_true)

        WHALE_BEGIN(object)
        CASE(OP_object):
            *sp++ = JS_NewObject(ctx);
            if (unlikely(JS_IsException(sp[-1])))
                goto exception;
            BREAK;
        WHALE_END(object)

        WHALE_BEGIN(special_object)
        CASE(OP_special_object):
            {
                int arg = WHALE_READ8();
                switch(arg) {
                case OP_SPECIAL_OBJECT_ARGUMENTS:
                    *sp++ = js_build_arguments(ctx, argc, argv);
                    if (unlikely(JS_IsException(sp[-1])))
                        goto exception;
                    break;
                case OP_SPECIAL_OBJECT_MAPPED_ARGUMENTS:
                    *sp++ = js_build_mapped_arguments(ctx, argc, argv,
                                                      sf, min_int(argc, b->arg_count));
                    if (unlikely(JS_IsException(sp[-1])))
                        goto exception;
                    break;
                case OP_SPECIAL_OBJECT_THIS_FUNC:
                    *sp++ = js_dup(sf->cur_func);
                    break;
                case OP_SPECIAL_OBJECT_NEW_TARGET:
                    *sp++ = js_dup(new_target);
                    break;
                case OP_SPECIAL_OBJECT_HOME_OBJECT:
                    {
                        JSObject *p1;
                        p1 = p->u.func.home_object;
                        if (unlikely(!p1))
                            *sp++ = JS_UNDEFINED;
                        else
                            *sp++ = js_dup(JS_MKPTR(JS_TAG_OBJECT, p1));
                    }
                    break;
                case OP_SPECIAL_OBJECT_VAR_OBJECT:
                    *sp++ = JS_NewObjectProto(ctx, JS_NULL);
                    if (unlikely(JS_IsException(sp[-1])))
                        goto exception;
                    break;
                case OP_SPECIAL_OBJECT_IMPORT_META:
                    *sp++ = js_import_meta(ctx);
                    if (unlikely(JS_IsException(sp[-1])))
                        goto exception;
                    break;
                case OP_SPECIAL_OBJECT_NULL_PROTO:
                    *sp++ = JS_NewObjectProtoClass(ctx, JS_NULL, JS_CLASS_OBJECT);
                    if (unlikely(JS_IsException(sp[-1])))
                        goto exception;
                    break;
                default:
                    abort();
                }
            }
            BREAK;
        WHALE_END(special_object)

        WHALE_BEGIN(rest)
        CASE(OP_rest):
            {
                int i, n, first = WHALE_IMM(get_u16(pc));
                pc += 2;
                i = min_int(first, argc);
                n = argc - i;
                *sp++ = js_create_array(ctx, n, n ? &argv[i] : NULL);
                if (unlikely(JS_IsException(sp[-1])))
                    goto exception;
            }
            BREAK;
        WHALE_END(rest)

        WHALE_BEGIN(drop)
        CASE(OP_drop):
            JS_FreeValue(ctx, sp[-1]);
            sp--;
            BREAK;
        WHALE_END(drop)

        WHALE_BEGIN(nip)
        CASE(OP_nip):
            JS_FreeValue(ctx, sp[-2]);
            sp[-2] = sp[-1];
            sp--;
            BREAK;
        WHALE_END(nip)

        WHALE_BEGIN(nip1)
        CASE(OP_nip1): /* a b c -> b c */
            JS_FreeValue(ctx, sp[-3]);
            sp[-3] = sp[-2];
            sp[-2] = sp[-1];
            sp--;
            BREAK;
        WHALE_END(nip1)

        WHALE_BEGIN(dup)
        CASE(OP_dup):
            sp[0] = js_dup(sp[-1]);
            sp++;
            BREAK;
        WHALE_END(dup)

        WHALE_BEGIN(dup2)
        CASE(OP_dup2): /* a b -> a b a b */
            sp[0] = js_dup(sp[-2]);
            sp[1] = js_dup(sp[-1]);
            sp += 2;
            BREAK;
        WHALE_END(dup2)

        WHALE_BEGIN(dup3)
        CASE(OP_dup3): /* a b c -> a b c a b c */
            sp[0] = js_dup(sp[-3]);
            sp[1] = js_dup(sp[-2]);
            sp[2] = js_dup(sp[-1]);
            sp += 3;
            BREAK;
        WHALE_END(dup3)

        WHALE_BEGIN(dup1)
        CASE(OP_dup1): /* a b -> a a b */
            sp[0] = sp[-1];
            sp[-1] = js_dup(sp[-2]);
            sp++;
            BREAK;
        WHALE_END(dup1)

        WHALE_BEGIN(insert2)
        CASE(OP_insert2): /* obj a -> a obj a (dup_x1) */
            sp[0] = sp[-1];
            sp[-1] = sp[-2];
            sp[-2] = js_dup(sp[0]);
            sp++;
            BREAK;
        WHALE_END(insert2)

        WHALE_BEGIN(insert3)
        CASE(OP_insert3): /* obj prop a -> a obj prop a (dup_x2) */
            sp[0] = sp[-1];
            sp[-1] = sp[-2];
            sp[-2] = sp[-3];
            sp[-3] = js_dup(sp[0]);
            sp++;
            BREAK;
        WHALE_END(insert3)

        WHALE_BEGIN(insert4)
        CASE(OP_insert4): /* this obj prop a -> a this obj prop a */
            sp[0] = sp[-1];
            sp[-1] = sp[-2];
            sp[-2] = sp[-3];
            sp[-3] = sp[-4];
            sp[-4] = js_dup(sp[0]);
            sp++;
            BREAK;
        WHALE_END(insert4)

        WHALE_BEGIN(perm3)
        CASE(OP_perm3): /* obj a b -> a obj b (213) */
            {
                JSValue tmp;
                tmp = sp[-2];
                sp[-2] = sp[-3];
                sp[-3] = tmp;
            }
            BREAK;
        WHALE_END(perm3)

        WHALE_BEGIN(rot3l)
        CASE(OP_rot3l): /* x a b -> a b x (231) */
            {
                JSValue tmp;
                tmp = sp[-3];
                sp[-3] = sp[-2];
                sp[-2] = sp[-1];
                sp[-1] = tmp;
            }
            BREAK;
        WHALE_END(rot3l)

        WHALE_BEGIN(rot4l)
        CASE(OP_rot4l): /* x a b c -> a b c x */
            {
                JSValue tmp;
                tmp = sp[-4];
                sp[-4] = sp[-3];
                sp[-3] = sp[-2];
                sp[-2] = sp[-1];
                sp[-1] = tmp;
            }
            BREAK;
        WHALE_END(rot4l)

        WHALE_BEGIN(rot5l)
        CASE(OP_rot5l): /* x a b c d -> a b c d x */
            {
                JSValue tmp;
                tmp = sp[-5];
                sp[-5] = sp[-4];
                sp[-4] = sp[-3];
                sp[-3] = sp[-2];
                sp[-2] = sp[-1];
                sp[-1] = tmp;
            }
            BREAK;
        WHALE_END(rot5l)

        WHALE_BEGIN(rot3r)
        CASE(OP_rot3r): /* a b x -> x a b (312) */
            {
                JSValue tmp;
                tmp = sp[-1];
                sp[-1] = sp[-2];
                sp[-2] = sp[-3];
                sp[-3] = tmp;
            }
            BREAK;
        WHALE_END(rot3r)

        WHALE_BEGIN(perm4)
        CASE(OP_perm4): /* obj prop a b -> a obj prop b */
            {
                JSValue tmp;
                tmp = sp[-2];
                sp[-2] = sp[-3];
                sp[-3] = sp[-4];
                sp[-4] = tmp;
            }
            BREAK;
        WHALE_END(perm4)

        WHALE_BEGIN(perm5)
        CASE(OP_perm5): /* this obj prop a b -> a this obj prop b */
            {
                JSValue tmp;
                tmp = sp[-2];
                sp[-2] = sp[-3];
                sp[-3] = sp[-4];
                sp[-4] = sp[-5];
                sp[-5] = tmp;
            }
            BREAK;
        WHALE_END(perm5)

        WHALE_BEGIN(swap)
        CASE(OP_swap): /* a b -> b a */
            {
                JSValue tmp;
                tmp = sp[-2];
                sp[-2] = sp[-1];
                sp[-1] = tmp;
            }
            BREAK;
        WHALE_END(swap)

        WHALE_BEGIN(swap2)
        CASE(OP_swap2): /* a b c d -> c d a b */
            {
                JSValue tmp1, tmp2;
                tmp1 = sp[-4];
                tmp2 = sp[-3];
                sp[-4] = sp[-2];
                sp[-3] = sp[-1];
                sp[-2] = tmp1;
                sp[-1] = tmp2;
            }
            BREAK;
        WHALE_END(swap2)

        WHALE_BEGIN(fclosure)
        CASE(OP_fclosure):
            {
                JSValue bfunc = js_dup(b->cpool[WHALE_IMM(get_u32(pc))]);
                pc += 4;
                *sp++ = js_closure(ctx, bfunc, var_refs, sf);
                if (unlikely(JS_IsException(sp[-1])))
                    goto exception;
            }
            BREAK;
        WHALE_END(fclosure)

        WHALE_BEGIN(call0)
        CASE(OP_call0):
        CASE(OP_call1):
        CASE(OP_call2):
        CASE(OP_call3):
            call_argc = opcode - OP_call0;
            goto has_call_argc;
        CASE(OP_call):
        CASE(OP_tail_call):
            {
                call_argc = WHALE_IMM(get_u16(pc));
                pc += 2;
                goto has_call_argc;
            has_call_argc:
                call_argv = sp - call_argc;
                sf->cur_pc = pc;
                ret_val = JS_CallInternal(ctx, call_argv[-1], JS_UNDEFINED,
                                          JS_UNDEFINED, call_argc,
                                          vc(call_argv), 0);
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                if (opcode == OP_tail_call)
                    goto done;
                for(i = -1; i < call_argc; i++)
                    JS_FreeValue(ctx, call_argv[i]);
                sp -= call_argc + 1;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(call0)
        WHALE_ALIAS(call1, call0)
        WHALE_ALIAS(call2, call0)
        WHALE_ALIAS(call3, call0)
        WHALE_ALIAS(call, call0)
        WHALE_ALIAS(tail_call, call0)

        WHALE_BEGIN(call_constructor)
        CASE(OP_call_constructor):
            {
                call_argc = WHALE_IMM(get_u16(pc));
                pc += 2;
                call_argv = sp - call_argc;
                sf->cur_pc = pc;
                ret_val = JS_CallConstructorInternal(ctx, call_argv[-2],
                                                     call_argv[-1], call_argc,
                                                     vc(call_argv), 0);
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                for(i = -2; i < call_argc; i++)
                    JS_FreeValue(ctx, call_argv[i]);
                sp -= call_argc + 2;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(call_constructor)

        WHALE_BEGIN(call_method)
        CASE(OP_call_method):
        CASE(OP_tail_call_method):
            {
                call_argc = WHALE_IMM(get_u16(pc));
                pc += 2;
                call_argv = sp - call_argc;
                sf->cur_pc = pc;
                ret_val = JS_CallInternal(ctx, call_argv[-1], call_argv[-2],
                                          JS_UNDEFINED, call_argc,
                                          vc(call_argv), 0);
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                if (opcode == OP_tail_call_method)
                    goto done;
                for(i = -2; i < call_argc; i++)
                    JS_FreeValue(ctx, call_argv[i]);
                sp -= call_argc + 2;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(call_method)
        WHALE_ALIAS(tail_call_method, call_method)

        WHALE_BEGIN(array_from)
        CASE(OP_array_from):
            {
                call_argc = WHALE_IMM(get_u16(pc));
                pc += 2;
                call_argv = sp - call_argc;
                ret_val = JS_NewArrayFrom(ctx, call_argc, call_argv);
                sp -= call_argc;
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(array_from)

        WHALE_BEGIN(apply)
        CASE(OP_apply):
            {
                int magic;
                magic = WHALE_IMM(get_u16(pc));
                pc += 2;
                sf->cur_pc = pc;

                ret_val = js_function_apply(ctx, sp[-3], 2, vc(&sp[-2]), magic);
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                JS_FreeValue(ctx, sp[-3]);
                JS_FreeValue(ctx, sp[-2]);
                JS_FreeValue(ctx, sp[-1]);
                sp -= 3;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(apply)

        WHALE_BEGIN(return)
        CASE(OP_return):
            ret_val = *--sp;
            goto done;
        WHALE_END(return)

        WHALE_BEGIN(return_undef)
        CASE(OP_return_undef):
            ret_val = JS_UNDEFINED;
            goto done;
        WHALE_END(return_undef)

        WHALE_BEGIN(check_ctor_return)
        CASE(OP_check_ctor_return):
            /* return true if 'this' should be returned */
            if (!JS_IsObject(sp[-1])) {
                if (!JS_IsUndefined(sp[-1])) {
                    JS_ThrowTypeError(caller_ctx, "derived class constructor must return an object or undefined");
                    goto exception;
                }
                sp[0] = JS_TRUE;
            } else {
                sp[0] = JS_FALSE;
            }
            sp++;
            BREAK;
        WHALE_END(check_ctor_return)

        WHALE_BEGIN(check_ctor)
        CASE(OP_check_ctor):
            if (JS_IsUndefined(new_target)) {
            non_ctor_call:
                JS_ThrowTypeError(ctx, "class constructors must be invoked with 'new'");
                goto exception;
            }
            BREAK;
        CASE(OP_init_ctor):
            {
                JSValue super, ret;
                sf->cur_pc = pc;
                if (JS_IsUndefined(new_target))
                    goto non_ctor_call;
                super = JS_GetPrototype(ctx, func_obj);
                if (JS_IsException(super))
                    goto exception;
                ret = JS_CallConstructor2(ctx, super, new_target, argc, argv);
                JS_FreeValue(ctx, super);
                if (JS_IsException(ret))
                    goto exception;
                *sp++ = ret;
            }
            BREAK;
        WHALE_END(check_ctor)
        WHALE_ALIAS(init_ctor, check_ctor)

        WHALE_BEGIN(check_brand)
        CASE(OP_check_brand):
            {
                int ret = JS_CheckBrand(ctx, sp[-2], sp[-1]);
                if (ret < 0)
                    goto exception;
                if (!ret) {
                    JS_ThrowTypeError(ctx, "invalid brand on object");
                    goto exception;
                }
            }
            BREAK;
        WHALE_END(check_brand)

        WHALE_BEGIN(add_brand)
        CASE(OP_add_brand):
            if (JS_AddBrand(ctx, sp[-2], sp[-1]) < 0)
                goto exception;
            JS_FreeValue(ctx, sp[-2]);
            JS_FreeValue(ctx, sp[-1]);
            sp -= 2;
            BREAK;
        WHALE_END(add_brand)

        WHALE_BEGIN(throw)
        CASE(OP_throw):
            JS_Throw(ctx, *--sp);
            goto exception;
        WHALE_END(throw)

        WHALE_BEGIN(throw_error)
        CASE(OP_throw_error):
#define JS_THROW_VAR_RO             0
#define JS_THROW_VAR_REDECL         1
#define JS_THROW_VAR_UNINITIALIZED  2
#define JS_THROW_ERROR_DELETE_SUPER   3
#define JS_THROW_ERROR_ITERATOR_THROW 4
            {
                JSAtom atom;
                int type;
                atom = get_u32(pc);
                type = WHALE_IMM(pc[4]);
                pc += 5;
                if (type == JS_THROW_VAR_RO)
                    JS_ThrowTypeErrorReadOnly(ctx, JS_PROP_THROW, atom);
                else
                if (type == JS_THROW_VAR_REDECL)
                    JS_ThrowSyntaxErrorVarRedeclaration(ctx, atom);
                else
                if (type == JS_THROW_VAR_UNINITIALIZED)
                    JS_ThrowReferenceErrorUninitialized(ctx, atom);
                else
                if (type == JS_THROW_ERROR_DELETE_SUPER)
                    JS_ThrowReferenceError(ctx, "unsupported reference to 'super'");
                else
                if (type == JS_THROW_ERROR_ITERATOR_THROW)
                    JS_ThrowTypeError(ctx, "iterator does not have a throw method");
                else
                    JS_ThrowInternalError(ctx, "invalid throw var type %d", type);
            }
            goto exception;
        WHALE_END(throw_error)

        WHALE_BEGIN(eval)
        CASE(OP_eval):
            {
                JSValue obj;
                int scope_idx;
                call_argc = WHALE_IMM(get_u16(pc));
                scope_idx = WHALE_EXTRA(get_u16(pc + 2)) - 1;
                pc += 4;
                call_argv = sp - call_argc;
                sf->cur_pc = pc;
                if (js_same_value(ctx, call_argv[-1], ctx->eval_obj)) {
                    if (call_argc >= 1)
                        obj = call_argv[0];
                    else
                        obj = JS_UNDEFINED;
                    ret_val = JS_EvalObject(ctx, JS_UNDEFINED, obj,
                                            JS_EVAL_TYPE_DIRECT, scope_idx);
                } else {
                    ret_val = JS_CallInternal(ctx, call_argv[-1], JS_UNDEFINED,
                                              JS_UNDEFINED, call_argc,
                                              vc(call_argv), 0);
                }
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                for(i = -1; i < call_argc; i++)
                    JS_FreeValue(ctx, call_argv[i]);
                sp -= call_argc + 1;
                *sp++ = ret_val;
            }
            BREAK;
            /* could merge with OP_apply */
        WHALE_END(eval)

        WHALE_BEGIN(apply_eval)
        CASE(OP_apply_eval):
            {
                int scope_idx;
                uint32_t len;
                JSValue *tab;
                JSValue obj;

                scope_idx = (int)WHALE_IMM(get_u16(pc)) - 1;
                pc += 2;
                sf->cur_pc = pc;
                tab = build_arg_list(ctx, &len, sp[-1]);
                if (!tab)
                    goto exception;
                if (js_same_value(ctx, sp[-2], ctx->eval_obj)) {
                    if (len >= 1)
                        obj = tab[0];
                    else
                        obj = JS_UNDEFINED;
                    ret_val = JS_EvalObject(ctx, JS_UNDEFINED, obj,
                                            JS_EVAL_TYPE_DIRECT, scope_idx);
                } else {
                    ret_val = JS_Call(ctx, sp[-2], JS_UNDEFINED, len, vc(tab));
                }
                free_arg_list(ctx, tab, len);
                if (unlikely(JS_IsException(ret_val)))
                    goto exception;
                JS_FreeValue(ctx, sp[-2]);
                JS_FreeValue(ctx, sp[-1]);
                sp -= 2;
                *sp++ = ret_val;
            }
            BREAK;
        WHALE_END(apply_eval)

        WHALE_BEGIN(regexp)
        CASE(OP_regexp):
            {
                sp[-2] = js_regexp_constructor_internal(ctx, JS_UNDEFINED,
                                                        sp[-2], sp[-1]);
                sp--;
                if (JS_IsException(sp[-1]))
                    goto exception;
            }
            BREAK;
        WHALE_END(regexp)

        WHALE_BEGIN(get_super)
        CASE(OP_get_super):
            {
                JSValue proto;
                proto = JS_GetPrototype(ctx, sp[-1]);
                if (JS_IsException(proto))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = proto;
            }
            BREAK;
        WHALE_END(get_super)

        WHALE_BEGIN(import)
        CASE(OP_import):
            {
                JSValue val;
                sf->cur_pc = pc;
                val = js_dynamic_import(ctx, sp[-2], sp[-1]);
                if (JS_IsException(val))
                    goto exception;
                JS_FreeValue(ctx, sp[-2]);
                JS_FreeValue(ctx, sp[-1]);
                sp--;
                sp[-1] = val;
            }
            BREAK;
        WHALE_END(import)

        WHALE_BEGIN(get_var_undef)
        CASE(OP_get_var_undef):
        CASE(OP_get_var):
            {
                JSValue val;
                JSAtom atom;
                atom = get_u32(pc);
                pc += 4;
                sf->cur_pc = pc;

                val = JS_GetGlobalVar(ctx, atom, opcode - OP_get_var_undef);
                if (unlikely(JS_IsException(val)))
                    goto exception;
                *sp++ = val;
            }
            BREAK;
        WHALE_END(get_var_undef)
        WHALE_ALIAS(get_var, get_var_undef)

        WHALE_BEGIN(put_var)
        CASE(OP_put_var):
        CASE(OP_put_var_init):
            {
                int ret;
                JSAtom atom;
                atom = get_u32(pc);
                pc += 4;
                sf->cur_pc = pc;

                ret = JS_SetGlobalVar(ctx, atom, sp[-1], opcode - OP_put_var);
                sp--;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(put_var)
        WHALE_ALIAS(put_var_init, put_var)

        WHALE_BEGIN(check_define_var)
        CASE(OP_check_define_var):
            {
                JSAtom atom;
                int flags;
                atom = get_u32(pc);
                flags = WHALE_IMM(pc[4]);
                pc += 5;
                if (JS_CheckDefineGlobalVar(ctx, atom, flags))
                    goto exception;
            }
            BREAK;
        WHALE_END(check_define_var)

        WHALE_BEGIN(define_var)
        CASE(OP_define_var):
            {
                JSAtom atom;
                int flags;
                atom = get_u32(pc);
                flags = WHALE_IMM(pc[4]);
                pc += 5;
                if (JS_DefineGlobalVar(ctx, atom, flags))
                    goto exception;
            }
            BREAK;
        WHALE_END(define_var)

        WHALE_BEGIN(define_func)
        CASE(OP_define_func):
            {
                JSAtom atom;
                int flags;
                atom = get_u32(pc);
                flags = WHALE_IMM(pc[4]);
                pc += 5;
                if (JS_DefineGlobalFunction(ctx, atom, sp[-1], flags))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(define_func)

        WHALE_BEGIN(get_loc)
        CASE(OP_get_loc):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                sp[0] = js_dup(var_buf[idx]);
                sp++;
            }
            BREAK;
        WHALE_END(get_loc)

        WHALE_BEGIN(put_loc)
        CASE(OP_put_loc):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, &var_buf[idx], sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_loc)

        WHALE_BEGIN(set_loc)
        CASE(OP_set_loc):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, &var_buf[idx], js_dup(sp[-1]));
            }
            BREAK;
        WHALE_END(set_loc)

        WHALE_BEGIN(get_arg)
        CASE(OP_get_arg):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                sp[0] = js_dup(arg_buf[idx]);
                sp++;
            }
            BREAK;
        WHALE_END(get_arg)

        WHALE_BEGIN(put_arg)
        CASE(OP_put_arg):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, &arg_buf[idx], sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_arg)

        WHALE_BEGIN(set_arg)
        CASE(OP_set_arg):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, &arg_buf[idx], js_dup(sp[-1]));
            }
            BREAK;
        WHALE_END(set_arg)

        WHALE_BEGIN(get_loc8)
        CASE(OP_get_loc8): *sp++ = js_dup(var_buf[WHALE_READ8()]); BREAK;
        WHALE_END(get_loc8)

        WHALE_BEGIN(put_loc8)
        CASE(OP_put_loc8): set_value(ctx, &var_buf[WHALE_READ8()], *--sp); BREAK;
        WHALE_END(put_loc8)

        WHALE_BEGIN(set_loc8)
        CASE(OP_set_loc8): set_value(ctx, &var_buf[WHALE_READ8()], js_dup(sp[-1])); BREAK;

        // Observation: get_loc0 and get_loc1 are individually very
        // frequent opcodes _and_ they are very often paired together,
        // making them ideal candidates for opcode fusion.
        WHALE_END(set_loc8)

        WHALE_BEGIN(get_loc0_loc1)
        CASE(OP_get_loc0_loc1):
            *sp++ = js_dup(var_buf[0]);
            *sp++ = js_dup(var_buf[1]);
            BREAK;
        WHALE_END(get_loc0_loc1)

        WHALE_BEGIN(get_loc0)
        CASE(OP_get_loc0): *sp++ = js_dup(var_buf[0]); BREAK;
        WHALE_END(get_loc0)

        WHALE_BEGIN(get_loc1)
        CASE(OP_get_loc1): *sp++ = js_dup(var_buf[1]); BREAK;
        WHALE_END(get_loc1)

        WHALE_BEGIN(get_loc2)
        CASE(OP_get_loc2): *sp++ = js_dup(var_buf[2]); BREAK;
        WHALE_END(get_loc2)

        WHALE_BEGIN(get_loc3)
        CASE(OP_get_loc3): *sp++ = js_dup(var_buf[3]); BREAK;
        WHALE_END(get_loc3)

        WHALE_BEGIN(put_loc0)
        CASE(OP_put_loc0): set_value(ctx, &var_buf[0], *--sp); BREAK;
        WHALE_END(put_loc0)

        WHALE_BEGIN(put_loc1)
        CASE(OP_put_loc1): set_value(ctx, &var_buf[1], *--sp); BREAK;
        WHALE_END(put_loc1)

        WHALE_BEGIN(put_loc2)
        CASE(OP_put_loc2): set_value(ctx, &var_buf[2], *--sp); BREAK;
        WHALE_END(put_loc2)

        WHALE_BEGIN(put_loc3)
        CASE(OP_put_loc3): set_value(ctx, &var_buf[3], *--sp); BREAK;
        WHALE_END(put_loc3)

        WHALE_BEGIN(set_loc0)
        CASE(OP_set_loc0): set_value(ctx, &var_buf[0], js_dup(sp[-1])); BREAK;
        WHALE_END(set_loc0)

        WHALE_BEGIN(set_loc1)
        CASE(OP_set_loc1): set_value(ctx, &var_buf[1], js_dup(sp[-1])); BREAK;
        WHALE_END(set_loc1)

        WHALE_BEGIN(set_loc2)
        CASE(OP_set_loc2): set_value(ctx, &var_buf[2], js_dup(sp[-1])); BREAK;
        WHALE_END(set_loc2)

        WHALE_BEGIN(set_loc3)
        CASE(OP_set_loc3): set_value(ctx, &var_buf[3], js_dup(sp[-1])); BREAK;
        WHALE_END(set_loc3)

        WHALE_BEGIN(get_arg0)
        CASE(OP_get_arg0): *sp++ = js_dup(arg_buf[0]); BREAK;
        WHALE_END(get_arg0)

        WHALE_BEGIN(get_arg1)
        CASE(OP_get_arg1): *sp++ = js_dup(arg_buf[1]); BREAK;
        WHALE_END(get_arg1)

        WHALE_BEGIN(get_arg2)
        CASE(OP_get_arg2): *sp++ = js_dup(arg_buf[2]); BREAK;
        WHALE_END(get_arg2)

        WHALE_BEGIN(get_arg3)
        CASE(OP_get_arg3): *sp++ = js_dup(arg_buf[3]); BREAK;
        WHALE_END(get_arg3)

        WHALE_BEGIN(put_arg0)
        CASE(OP_put_arg0): set_value(ctx, &arg_buf[0], *--sp); BREAK;
        WHALE_END(put_arg0)

        WHALE_BEGIN(put_arg1)
        CASE(OP_put_arg1): set_value(ctx, &arg_buf[1], *--sp); BREAK;
        WHALE_END(put_arg1)

        WHALE_BEGIN(put_arg2)
        CASE(OP_put_arg2): set_value(ctx, &arg_buf[2], *--sp); BREAK;
        WHALE_END(put_arg2)

        WHALE_BEGIN(put_arg3)
        CASE(OP_put_arg3): set_value(ctx, &arg_buf[3], *--sp); BREAK;
        WHALE_END(put_arg3)

        WHALE_BEGIN(set_arg0)
        CASE(OP_set_arg0): set_value(ctx, &arg_buf[0], js_dup(sp[-1])); BREAK;
        WHALE_END(set_arg0)

        WHALE_BEGIN(set_arg1)
        CASE(OP_set_arg1): set_value(ctx, &arg_buf[1], js_dup(sp[-1])); BREAK;
        WHALE_END(set_arg1)

        WHALE_BEGIN(set_arg2)
        CASE(OP_set_arg2): set_value(ctx, &arg_buf[2], js_dup(sp[-1])); BREAK;
        WHALE_END(set_arg2)

        WHALE_BEGIN(set_arg3)
        CASE(OP_set_arg3): set_value(ctx, &arg_buf[3], js_dup(sp[-1])); BREAK;
        WHALE_END(set_arg3)

        WHALE_BEGIN(get_var_ref0)
        CASE(OP_get_var_ref0): *sp++ = js_dup(*var_refs[0]->pvalue); BREAK;
        WHALE_END(get_var_ref0)

        WHALE_BEGIN(get_var_ref1)
        CASE(OP_get_var_ref1): *sp++ = js_dup(*var_refs[1]->pvalue); BREAK;
        WHALE_END(get_var_ref1)

        WHALE_BEGIN(get_var_ref2)
        CASE(OP_get_var_ref2): *sp++ = js_dup(*var_refs[2]->pvalue); BREAK;
        WHALE_END(get_var_ref2)

        WHALE_BEGIN(get_var_ref3)
        CASE(OP_get_var_ref3): *sp++ = js_dup(*var_refs[3]->pvalue); BREAK;
        WHALE_END(get_var_ref3)

        WHALE_BEGIN(put_var_ref0)
        CASE(OP_put_var_ref0): set_value(ctx, var_refs[0]->pvalue, *--sp); BREAK;
        WHALE_END(put_var_ref0)

        WHALE_BEGIN(put_var_ref1)
        CASE(OP_put_var_ref1): set_value(ctx, var_refs[1]->pvalue, *--sp); BREAK;
        WHALE_END(put_var_ref1)

        WHALE_BEGIN(put_var_ref2)
        CASE(OP_put_var_ref2): set_value(ctx, var_refs[2]->pvalue, *--sp); BREAK;
        WHALE_END(put_var_ref2)

        WHALE_BEGIN(put_var_ref3)
        CASE(OP_put_var_ref3): set_value(ctx, var_refs[3]->pvalue, *--sp); BREAK;
        WHALE_END(put_var_ref3)

        WHALE_BEGIN(set_var_ref0)
        CASE(OP_set_var_ref0): set_value(ctx, var_refs[0]->pvalue, js_dup(sp[-1])); BREAK;
        WHALE_END(set_var_ref0)

        WHALE_BEGIN(set_var_ref1)
        CASE(OP_set_var_ref1): set_value(ctx, var_refs[1]->pvalue, js_dup(sp[-1])); BREAK;
        WHALE_END(set_var_ref1)

        WHALE_BEGIN(set_var_ref2)
        CASE(OP_set_var_ref2): set_value(ctx, var_refs[2]->pvalue, js_dup(sp[-1])); BREAK;
        WHALE_END(set_var_ref2)

        WHALE_BEGIN(set_var_ref3)
        CASE(OP_set_var_ref3): set_value(ctx, var_refs[3]->pvalue, js_dup(sp[-1])); BREAK;
        WHALE_END(set_var_ref3)

        WHALE_BEGIN(get_var_ref)
        CASE(OP_get_var_ref):
            {
                int idx;
                JSValue val;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                val = *var_refs[idx]->pvalue;
                sp[0] = js_dup(val);
                sp++;
            }
            BREAK;
        WHALE_END(get_var_ref)

        WHALE_BEGIN(put_var_ref)
        CASE(OP_put_var_ref):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, var_refs[idx]->pvalue, sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_var_ref)

        WHALE_BEGIN(set_var_ref)
        CASE(OP_set_var_ref):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, var_refs[idx]->pvalue, js_dup(sp[-1]));
            }
            BREAK;
        WHALE_END(set_var_ref)

        WHALE_BEGIN(get_var_ref_check)
        CASE(OP_get_var_ref_check):
            {
                int idx;
                JSValue val;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                val = *var_refs[idx]->pvalue;
                if (unlikely(JS_IsUninitialized(val))) {
                    JS_ThrowReferenceErrorUninitialized2(ctx, b, idx, true);
                    goto exception;
                }
                sp[0] = js_dup(val);
                sp++;
            }
            BREAK;
        WHALE_END(get_var_ref_check)

        WHALE_BEGIN(put_var_ref_check)
        CASE(OP_put_var_ref_check):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                if (unlikely(JS_IsUninitialized(*var_refs[idx]->pvalue))) {
                    JS_ThrowReferenceErrorUninitialized2(ctx, b, idx, true);
                    goto exception;
                }
                set_value(ctx, var_refs[idx]->pvalue, sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_var_ref_check)

        WHALE_BEGIN(put_var_ref_check_init)
        CASE(OP_put_var_ref_check_init):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                if (unlikely(!JS_IsUninitialized(*var_refs[idx]->pvalue))) {
                    JS_ThrowReferenceErrorUninitialized2(ctx, b, idx, true);
                    goto exception;
                }
                set_value(ctx, var_refs[idx]->pvalue, sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_var_ref_check_init)

        WHALE_BEGIN(set_loc_uninitialized)
        CASE(OP_set_loc_uninitialized):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                set_value(ctx, &var_buf[idx], JS_UNINITIALIZED);
            }
            BREAK;
        WHALE_END(set_loc_uninitialized)

        WHALE_BEGIN(get_loc_check)
        CASE(OP_get_loc_check):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                if (unlikely(JS_IsUninitialized(var_buf[idx]))) {
                    JS_ThrowReferenceErrorUninitialized2(caller_ctx, b, idx,
                                                         false);
                    goto exception;
                }
                sp[0] = js_dup(var_buf[idx]);
                sp++;
            }
            BREAK;
        WHALE_END(get_loc_check)

        WHALE_BEGIN(put_loc_check)
        CASE(OP_put_loc_check):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                if (unlikely(JS_IsUninitialized(var_buf[idx]))) {
                    JS_ThrowReferenceErrorUninitialized2(caller_ctx, b, idx,
                                                         false);
                    goto exception;
                }
                set_value(ctx, &var_buf[idx], sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_loc_check)

        WHALE_BEGIN(put_loc_check_init)
        CASE(OP_put_loc_check_init):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                if (unlikely(!JS_IsUninitialized(var_buf[idx]))) {
                    JS_ThrowReferenceError(caller_ctx,
                                           "'this' can be initialized only once");
                    goto exception;
                }
                set_value(ctx, &var_buf[idx], sp[-1]);
                sp--;
            }
            BREAK;
        WHALE_END(put_loc_check_init)

        WHALE_BEGIN(close_loc)
        CASE(OP_close_loc):
            {
                int idx;
                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                close_lexical_var(ctx, b, sf, idx);
            }
            BREAK;
        WHALE_END(close_loc)

        WHALE_BEGIN(make_loc_ref)
        CASE(OP_make_loc_ref):
        CASE(OP_make_arg_ref):
        CASE(OP_make_var_ref_ref):
            {
                JSVarRef *var_ref;
                JSProperty *pr;
                JSAtom atom;
                int idx;
                atom = get_u32(pc);
                idx = WHALE_IMM(get_u16(pc + 4));
                pc += 6;
                *sp++ = JS_NewObjectProto(ctx, JS_NULL);
                if (unlikely(JS_IsException(sp[-1])))
                    goto exception;
                if (opcode == OP_make_var_ref_ref) {
                    var_ref = var_refs[idx];
                    JS_REF_COUNT(var_ref)++;
                } else {
                    var_ref = get_var_ref(ctx, sf, idx, opcode == OP_make_arg_ref);
                    if (!var_ref)
                        goto exception;
                }
                pr = add_property(ctx, JS_VALUE_GET_OBJ(sp[-1]), atom,
                                  JS_PROP_WRITABLE | JS_PROP_VARREF);
                if (!pr) {
                    free_var_ref(rt, var_ref);
                    goto exception;
                }
                pr->u.var_ref = var_ref;
                *sp++ = JS_AtomToValue(ctx, atom);
            }
            BREAK;
        WHALE_END(make_loc_ref)
        WHALE_ALIAS(make_arg_ref, make_loc_ref)
        WHALE_ALIAS(make_var_ref_ref, make_loc_ref)

        WHALE_BEGIN(make_var_ref)
        CASE(OP_make_var_ref):
            {
                JSAtom atom;
                atom = get_u32(pc);
                pc += 4;

                if (JS_GetGlobalVarRef(ctx, atom, sp))
                    goto exception;
                sp += 2;
            }
            BREAK;
        WHALE_END(make_var_ref)

        WHALE_BEGIN(goto)
        CASE(OP_goto):
            {
                int32_t whale_d = (int32_t)WHALE_IMM(get_u32(pc));
                pc += whale_d;
                if (whale_d < 0)            /* back edge: hot loop */
                    WHALE_BACKEDGE(ctx, b);
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(goto)

        WHALE_BEGIN(goto16)
        CASE(OP_goto16):
            {
                int32_t whale_d = (int16_t)WHALE_IMM(get_u16(pc));
                pc += whale_d;
                if (whale_d < 0)
                    WHALE_BACKEDGE(ctx, b);
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(goto16)

        WHALE_BEGIN(goto8)
        CASE(OP_goto8):
            {
                int32_t whale_d = (int8_t)WHALE_IMM(pc[0]);
                pc += whale_d;
                if (whale_d < 0)
                    WHALE_BACKEDGE(ctx, b);
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(goto8)

        WHALE_BEGIN(if_true)
        CASE(OP_if_true):
            {
                int res;
                JSValue op1;

                op1 = sp[-1];
                pc += 4;
                if ((uint32_t)JS_VALUE_GET_TAG(op1) <= JS_TAG_UNDEFINED) {
                    res = JS_VALUE_GET_INT(op1);
                } else {
                    res = JS_ToBoolFree(ctx, op1);
                }
                sp--;
                if (res) {
                    pc += (int32_t)WHALE_IMM(get_u32(pc - 4)) - 4;
                }
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(if_true)

        WHALE_BEGIN(if_false)
        CASE(OP_if_false):
            {
                int res;
                JSValue op1;

                op1 = sp[-1];
                pc += 4;
                if ((uint32_t)JS_VALUE_GET_TAG(op1) <= JS_TAG_UNDEFINED) {
                    res = JS_VALUE_GET_INT(op1);
                } else {
                    res = JS_ToBoolFree(ctx, op1);
                }
                sp--;
                if (!res) {
                    pc += (int32_t)WHALE_IMM(get_u32(pc - 4)) - 4;
                }
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(if_false)

        WHALE_BEGIN(if_true8)
        CASE(OP_if_true8):
            {
                int res;
                JSValue op1;

                op1 = sp[-1];
                pc += 1;
                if ((uint32_t)JS_VALUE_GET_TAG(op1) <= JS_TAG_UNDEFINED) {
                    res = JS_VALUE_GET_INT(op1);
                } else {
                    res = JS_ToBoolFree(ctx, op1);
                }
                sp--;
                if (res) {
                    pc += (int8_t)WHALE_IMM(pc[-1]) - 1;
                }
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(if_true8)

        WHALE_BEGIN(if_false8)
        CASE(OP_if_false8):
            {
                int res;
                JSValue op1;

                op1 = sp[-1];
                pc += 1;
                if ((uint32_t)JS_VALUE_GET_TAG(op1) <= JS_TAG_UNDEFINED) {
                    res = JS_VALUE_GET_INT(op1);
                } else {
                    res = JS_ToBoolFree(ctx, op1);
                }
                sp--;
                if (!res) {
                    pc += (int8_t)WHALE_IMM(pc[-1]) - 1;
                }
                if (unlikely(js_poll_interrupts(ctx)))
                    goto exception;
            }
            BREAK;
        WHALE_END(if_false8)

        WHALE_BEGIN(catch)
        CASE(OP_catch):
            {
                int32_t diff;
                diff = (int32_t)WHALE_IMM(get_u32(pc));
                sp[0] = JS_NewCatchOffset(ctx, pc + diff - b->byte_code_buf);
                sp++;
                pc += 4;
            }
            BREAK;
        WHALE_END(catch)

        WHALE_BEGIN(gosub)
        CASE(OP_gosub):
            {
                int32_t diff;
                diff = (int32_t)WHALE_IMM(get_u32(pc));
                /* XXX: should have a different tag to avoid security flaw */
                sp[0] = js_int32(pc + 4 - b->byte_code_buf);
                sp++;
                pc += diff;
            }
            BREAK;
        WHALE_END(gosub)

        WHALE_BEGIN(ret)
        CASE(OP_ret):
            {
                JSValue op1;
                uint32_t pos;
                op1 = sp[-1];
                if (unlikely(JS_VALUE_GET_TAG(op1) != JS_TAG_INT))
                    goto ret_fail;
                pos = JS_VALUE_GET_INT(op1);
                if (unlikely(pos >= b->byte_code_len)) {
                ret_fail:
                    JS_ThrowInternalError(ctx, "invalid ret value");
                    goto exception;
                }
                sp--;
                pc = b->byte_code_buf + pos;
            }
            BREAK;
        WHALE_END(ret)

        WHALE_BEGIN(for_in_start)
        CASE(OP_for_in_start):
            sf->cur_pc = pc;
            if (js_for_in_start(ctx, sp))
                goto exception;
            BREAK;
        WHALE_END(for_in_start)

        WHALE_BEGIN(for_in_next)
        CASE(OP_for_in_next):
            sf->cur_pc = pc;
            if (js_for_in_next(ctx, sp))
                goto exception;
            sp += 2;
            BREAK;
        WHALE_END(for_in_next)

        WHALE_BEGIN(for_of_start)
        CASE(OP_for_of_start):
            sf->cur_pc = pc;
            if (js_for_of_start(ctx, sp, false))
                goto exception;
            sp += 1;
            *sp++ = JS_NewCatchOffset(ctx, 0);
            BREAK;
        WHALE_END(for_of_start)

        WHALE_BEGIN(for_of_next)
        CASE(OP_for_of_next):
            {
                int offset = -3 - (int)WHALE_IMM(pc[0]);
                pc += 1;
                sf->cur_pc = pc;
                if (js_for_of_next(ctx, sp, offset))
                    goto exception;
                sp += 2;
            }
            BREAK;
        WHALE_END(for_of_next)

        WHALE_BEGIN(for_await_of_start)
        CASE(OP_for_await_of_start):
            sf->cur_pc = pc;
            if (js_for_of_start(ctx, sp, true))
                goto exception;
            sp += 1;
            *sp++ = JS_NewCatchOffset(ctx, 0);
            BREAK;
        WHALE_END(for_await_of_start)

        WHALE_BEGIN(iterator_get_value_done)
        CASE(OP_iterator_get_value_done):
            sf->cur_pc = pc;
            if (js_iterator_get_value_done(ctx, sp))
                goto exception;
            sp += 1;
            BREAK;
        WHALE_END(iterator_get_value_done)

        WHALE_BEGIN(check_object)
        CASE(OP_check_object):
            if (unlikely(!JS_IsObject(sp[-1]))) {
                JS_ThrowTypeErrorNotAnObject(ctx);
                goto exception;
            }
            BREAK;
        WHALE_END(check_object)

        WHALE_BEGIN(iterator_close)
        CASE(OP_iterator_close):
            /* iter_obj next catch_offset -> */
            sp--; /* drop the catch offset to avoid getting caught by exception */
            JS_FreeValue(ctx, sp[-1]); /* drop the next method */
            sp--;
            if (!JS_IsUndefined(sp[-1])) {
                sf->cur_pc = pc;
                if (JS_IteratorClose(ctx, sp[-1], false))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
            }
            sp--;
            BREAK;
        WHALE_END(iterator_close)

        WHALE_BEGIN(nip_catch)
        CASE(OP_nip_catch):
            {
                JSValue ret_val;
                /* catch_offset ... ret_val -> ret_eval */
                ret_val = *--sp;
                while (sp > stack_buf &&
                       JS_VALUE_GET_TAG(sp[-1]) != JS_TAG_CATCH_OFFSET) {
                    JS_FreeValue(ctx, *--sp);
                }
                if (unlikely(sp == stack_buf)) {
                    JS_ThrowInternalError(ctx, "nip_catch");
                    JS_FreeValue(ctx, ret_val);
                    goto exception;
                }
                sp[-1] = ret_val;
            }
            BREAK;
        WHALE_END(nip_catch)

        WHALE_BEGIN(using_dispose_init)
        CASE(OP_using_dispose_init):
            sp[0] = JS_UNINITIALIZED;
            sp++;
            BREAK;
        WHALE_END(using_dispose_init)

        WHALE_BEGIN(using_dispose)
        CASE(OP_using_dispose):
            {
                int idx;
                JSValueConst val, method;
                JSValue ret, error_state;

                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                val = var_buf[idx];
                method = var_buf[idx + 1];
                error_state = sp[-1];

                if (JS_IsNull(val) || JS_IsUndefined(val) ||
                    JS_IsUninitialized(val)) {
                    /* null/undefined (spec-permitted) or uninitialized
                       (declaration threw before assignment). */
                    BREAK;
                }
                sf->cur_pc = pc;
                ret = JS_Call(ctx, method, val, 0, NULL);
                if (JS_IsException(ret)) {
                    JSValue new_error = JS_GetException(ctx);
                    if (!JS_IsUninitialized(error_state)) {
                        JSValue se;
                        se = js_new_suppressed_error(ctx, new_error,
                                                     error_state);
                        JS_FreeValue(ctx, new_error);
                        JS_FreeValue(ctx, error_state);
                        if (JS_IsException(se)) {
                            sp[-1] = JS_GetException(ctx);
                        } else {
                            sp[-1] = se;
                        }
                    } else {
                        sp[-1] = new_error;
                    }
                } else {
                    JS_FreeValue(ctx, ret);
                }
            }
            BREAK;
        WHALE_END(using_dispose)

        WHALE_BEGIN(using_dispose_async)
        CASE(OP_using_dispose_async):
            {
                int idx;
                JSValueConst val, method;
                JSValue ret;

                idx = WHALE_IMM(get_u16(pc));
                pc += 2;
                val = var_buf[idx];
                method = var_buf[idx + 1];

                if (JS_IsNull(val) || JS_IsUndefined(val) ||
                    JS_IsUninitialized(val)) {
                    sp[0] = JS_UNDEFINED;
                    sp++;
                    BREAK;
                }
                sf->cur_pc = pc;
                ret = JS_Call(ctx, method, val, 0, NULL);
                if (JS_IsException(ret))
                    goto exception;
                sp[0] = ret;
                sp++;
            }
            BREAK;
        WHALE_END(using_dispose_async)

        WHALE_BEGIN(using_dispose_merge)
        CASE(OP_using_dispose_merge):
            {
                JSValue new_error = sp[-1];
                JSValue error_state = sp[-2];
                sp--;
                if (!JS_IsUninitialized(error_state)) {
                    JSValue se = js_new_suppressed_error(ctx, new_error,
                                                         error_state);
                    JS_FreeValue(ctx, new_error);
                    JS_FreeValue(ctx, error_state);
                    if (JS_IsException(se)) {
                        sp[-1] = JS_GetException(ctx);
                    } else {
                        sp[-1] = se;
                    }
                } else {
                    sp[-1] = new_error;
                }
            }
            BREAK;
        WHALE_END(using_dispose_merge)

        WHALE_BEGIN(using_dispose_end)
        CASE(OP_using_dispose_end):
            {
                JSValue error_state = sp[-1];
                sp--;
                if (!JS_IsUninitialized(error_state)) {
                    JS_Throw(ctx, error_state);
                    goto exception;
                }
            }
            BREAK;
        WHALE_END(using_dispose_end)

        WHALE_BEGIN(using_check)
        CASE(OP_using_check):
            {
                int hint = WHALE_IMM(pc[0]);
                JSValue method;
                pc += 1;
                sf->cur_pc = pc;
                if (js_op_using_check(ctx, sp[-1], hint, &method))
                    goto exception;
                sp[0] = method;
                sp++;
            }
            BREAK;
        WHALE_END(using_check)

        WHALE_BEGIN(iterator_next)
        CASE(OP_iterator_next):
            /* stack: iter_obj next catch_offset val */
            {
                JSValue ret;
                sf->cur_pc = pc;
                ret = JS_Call(ctx, sp[-3], sp[-4], 1, vc(sp - 1));
                if (JS_IsException(ret))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = ret;
            }
            BREAK;
        WHALE_END(iterator_next)

        WHALE_BEGIN(iterator_call)
        CASE(OP_iterator_call):
            /* stack: iter_obj next catch_offset val */
            {
                JSValue method, ret;
                bool ret_flag;
                int flags;
                flags = WHALE_READ8();
                sf->cur_pc = pc;
                method = JS_GetProperty(ctx, sp[-4], (flags & 1) ?
                                        JS_ATOM_throw : JS_ATOM_return);
                if (JS_IsException(method))
                    goto exception;
                if (JS_IsUndefined(method) || JS_IsNull(method)) {
                    ret_flag = true;
                } else {
                    if (flags & 2) {
                        /* no argument */
                        ret = JS_CallFree(ctx, method, sp[-4],
                                          0, NULL);
                    } else {
                        ret = JS_CallFree(ctx, method, sp[-4],
                                          1, vc(sp - 1));
                    }
                    if (JS_IsException(ret))
                        goto exception;
                    JS_FreeValue(ctx, sp[-1]);
                    sp[-1] = ret;
                    ret_flag = false;
                }
                sp[0] = js_bool(ret_flag);
                sp += 1;
            }
            BREAK;
        WHALE_END(iterator_call)

        WHALE_BEGIN(lnot)
        CASE(OP_lnot):
            {
                int res;
                JSValue op1;

                op1 = sp[-1];
                if ((uint32_t)JS_VALUE_GET_TAG(op1) <= JS_TAG_UNDEFINED) {
                    res = JS_VALUE_GET_INT(op1) != 0;
                } else {
                    res = JS_ToBoolFree(ctx, op1);
                }
                sp[-1] = js_bool(!res);
            }
            BREAK;
        WHALE_END(lnot)

        WHALE_BEGIN(get_field)
        CASE(OP_get_field):
            {
                JSValue val, obj;
                JSAtom atom;
                JSObject *p;
                JSProperty *pr;
                JSShapeProperty *prs;

                atom = get_u32(pc);
                pc += 4;

                obj = sp[-1];
                if (likely(JS_VALUE_GET_TAG(obj) == JS_TAG_OBJECT)) {
                    p = JS_VALUE_GET_OBJ(obj);
                    /* WhaleJS: only while this function is being profiled, which is
                       the last few calls before it is compiled. pc has already moved
                       past the atom operand, so pc - 4 is the site's offset - the
                       same key the generator uses. */
                    if (unlikely(b->whale_prof_on))
                        whale_prof_record(rt, b, (uint32_t)(pc - 4 - b->byte_code_buf), p->shape);
                    /* WhaleJS: an object built by compiled code keeps its fields in
                       flat columns, not in `prop`, so find_own_property() below
                       cannot see them. Hand it to the struct-aware path in
                       JS_GetPropertyInternal - otherwise a struct that escaped to
                       interpreted code reads back every field as undefined. */
                    if (unlikely(p->class_id == JS_CLASS_WHALE_STRUCT))
                        goto get_field_slow_path;
                    for(;;) {
                        prs = find_own_property(&pr, p, atom);
                        if (prs) {
                            /* found */
                            if (unlikely(prs->flags & JS_PROP_TMASK))
                                goto get_field_slow_path;
                            val = js_dup(pr->u.value);
                            break;
                        }
                        if (unlikely(p->is_exotic)) {
                            /* XXX: should avoid the slow path for arrays
                               and typed arrays by ensuring that 'prop' is
                               not numeric */
                            obj = JS_MKPTR(JS_TAG_OBJECT, p);
                            goto get_field_slow_path;
                        }
                        p = p->shape->proto;
                        if (!p) {
                            val = JS_UNDEFINED;
                            break;
                        }
                    }
                } else {
                get_field_slow_path:
                    sf->cur_pc = pc;
                    val = JS_GetPropertyInternal(ctx, obj, atom, sp[-1], false);
                    if (unlikely(JS_IsException(val)))
                        goto exception;
                }
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = val;
            }
            BREAK;
        WHALE_END(get_field)

        WHALE_BEGIN(get_field2)
        CASE(OP_get_field2):
            {
                JSValue val, obj;
                JSAtom atom;
                JSObject *p;
                JSProperty *pr;
                JSShapeProperty *prs;

                atom = get_u32(pc);
                pc += 4;

                obj = sp[-1];
                if (likely(JS_VALUE_GET_TAG(obj) == JS_TAG_OBJECT)) {
                    p = JS_VALUE_GET_OBJ(obj);
                    /* WhaleJS: only while this function is being profiled, which is
                       the last few calls before it is compiled. pc has already moved
                       past the atom operand, so pc - 4 is the site's offset - the
                       same key the generator uses. */
                    if (unlikely(b->whale_prof_on))
                        whale_prof_record(rt, b, (uint32_t)(pc - 4 - b->byte_code_buf), p->shape);
                    /* WhaleJS: struct columns are not in `prop` - see OP_get_field. */
                    if (unlikely(p->class_id == JS_CLASS_WHALE_STRUCT))
                        goto get_field2_slow_path;
                    for(;;) {
                        prs = find_own_property(&pr, p, atom);
                        if (prs) {
                            /* found */
                            if (unlikely(prs->flags & JS_PROP_TMASK))
                                goto get_field2_slow_path;
                            val = js_dup(pr->u.value);
                            break;
                        }
                        if (unlikely(p->is_exotic)) {
                            /* XXX: should avoid the slow path for arrays
                               and typed arrays by ensuring that 'prop' is
                               not numeric */
                            obj = JS_MKPTR(JS_TAG_OBJECT, p);
                            goto get_field2_slow_path;
                        }
                        p = p->shape->proto;
                        if (!p) {
                            val = JS_UNDEFINED;
                            break;
                        }
                    }
                } else {
                get_field2_slow_path:
                    sf->cur_pc = pc;
                    val = JS_GetPropertyInternal(ctx, obj, atom, sp[-1], false);
                    if (unlikely(JS_IsException(val)))
                        goto exception;
                }
                *sp++ = val;
            }
            BREAK;
        WHALE_END(get_field2)

        WHALE_BEGIN(put_field)
        CASE(OP_put_field):
            {
                int ret;
                JSValue obj;
                JSAtom atom;
                JSObject *p;
                JSProperty *pr;
                JSShapeProperty *prs;

                atom = get_u32(pc);
                pc += 4;

                obj = sp[-2];
                if (likely(JS_VALUE_GET_TAG(obj) == JS_TAG_OBJECT)) {
                    p = JS_VALUE_GET_OBJ(obj);
                    prs = find_own_property(&pr, p, atom);
                    if (!prs)
                        goto put_field_slow_path;
                    if (likely((prs->flags & (JS_PROP_TMASK | JS_PROP_WRITABLE |
                                              JS_PROP_LENGTH)) == JS_PROP_WRITABLE)) {
                        /* fast path */
                        set_value(ctx, &pr->u.value, sp[-1]);
                    } else {
                        goto put_field_slow_path;
                    }
                    JS_FreeValue(ctx, obj);
                    sp -= 2;
                } else {
                put_field_slow_path:
                    sf->cur_pc = pc;
                    ret = JS_SetPropertyInternal2(ctx, obj, atom, sp[-1], obj,
                                                  JS_PROP_THROW_STRICT);
                    JS_FreeValue(ctx, obj);
                    sp -= 2;
                    if (unlikely(ret < 0))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(put_field)

        WHALE_BEGIN(private_symbol)
        CASE(OP_private_symbol):
            {
                JSAtom atom;
                JSValue val;

                atom = get_u32(pc);
                pc += 4;
                val = JS_NewSymbolFromAtom(ctx, atom, JS_ATOM_TYPE_PRIVATE);
                if (JS_IsException(val))
                    goto exception;
                *sp++ = val;
            }
            BREAK;
        WHALE_END(private_symbol)

        WHALE_BEGIN(get_private_field)
        CASE(OP_get_private_field):
            {
                JSValue val;
                sf->cur_pc = pc;
                val = JS_GetPrivateField(ctx, sp[-2], sp[-1]);
                JS_FreeValue(ctx, sp[-1]);
                JS_FreeValue(ctx, sp[-2]);
                sp[-2] = val;
                sp--;
                if (unlikely(JS_IsException(val)))
                    goto exception;
            }
            BREAK;
        WHALE_END(get_private_field)

        WHALE_BEGIN(put_private_field)
        CASE(OP_put_private_field):
            {
                int ret;
                sf->cur_pc = pc;
                ret = JS_SetPrivateField(ctx, sp[-3], sp[-1], sp[-2]);
                JS_FreeValue(ctx, sp[-3]);
                JS_FreeValue(ctx, sp[-1]);
                sp -= 3;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(put_private_field)

        WHALE_BEGIN(define_private_field)
        CASE(OP_define_private_field):
            {
                int ret;
                ret = JS_DefinePrivateField(ctx, sp[-3], sp[-2], sp[-1]);
                JS_FreeValue(ctx, sp[-2]);
                sp -= 2;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(define_private_field)

        WHALE_BEGIN(define_field)
        CASE(OP_define_field):
            {
                int ret;
                JSAtom atom;
                atom = get_u32(pc);
                pc += 4;

                ret = JS_DefinePropertyValue(ctx, sp[-2], atom, sp[-1],
                                             JS_PROP_C_W_E | JS_PROP_THROW);
                sp--;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(define_field)

        WHALE_BEGIN(set_name)
        CASE(OP_set_name):
            {
                int ret;
                JSAtom atom;
                atom = get_u32(pc);
                pc += 4;

                ret = JS_DefineObjectName(ctx, sp[-1], atom, JS_PROP_CONFIGURABLE);
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(set_name)

        WHALE_BEGIN(set_name_computed)
        CASE(OP_set_name_computed):
            {
                int ret;
                ret = JS_DefineObjectNameComputed(ctx, sp[-1], sp[-2], JS_PROP_CONFIGURABLE);
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(set_name_computed)

        WHALE_BEGIN(set_proto)
        CASE(OP_set_proto):
            {
                JSValue proto;
                proto = sp[-1];
                if (JS_IsObject(proto) || JS_IsNull(proto)) {
                    if (JS_SetPrototypeInternal(ctx, sp[-2], proto, true) < 0)
                        goto exception;
                }
                JS_FreeValue(ctx, proto);
                sp--;
            }
            BREAK;
        WHALE_END(set_proto)

        WHALE_BEGIN(set_home_object)
        CASE(OP_set_home_object):
            js_method_set_home_object(ctx, sp[-1], sp[-2]);
            BREAK;
        WHALE_END(set_home_object)

        WHALE_BEGIN(define_method)
        CASE(OP_define_method):
        CASE(OP_define_method_computed):
            {
                JSValue getter, setter, value;
                JSValue obj;
                JSAtom atom;
                int flags, ret, op_flags;
                bool is_computed;
#define OP_DEFINE_METHOD_METHOD 0
#define OP_DEFINE_METHOD_GETTER 1
#define OP_DEFINE_METHOD_SETTER 2
#define OP_DEFINE_METHOD_ENUMERABLE 4

                is_computed = (opcode == OP_define_method_computed);
                if (is_computed) {
                    atom = JS_ValueToAtom(ctx, sp[-2]);
                    if (unlikely(atom == JS_ATOM_NULL))
                        goto exception;
                    opcode += OP_define_method - OP_define_method_computed;
                } else {
                    atom = get_u32(pc);
                    pc += 4;
                }
                op_flags = WHALE_READ8();

                obj = sp[-2 - is_computed];
                flags = JS_PROP_HAS_CONFIGURABLE | JS_PROP_CONFIGURABLE |
                    JS_PROP_HAS_ENUMERABLE | JS_PROP_THROW;
                if (op_flags & OP_DEFINE_METHOD_ENUMERABLE)
                    flags |= JS_PROP_ENUMERABLE;
                op_flags &= 3;
                value = JS_UNDEFINED;
                getter = JS_UNDEFINED;
                setter = JS_UNDEFINED;
                if (op_flags == OP_DEFINE_METHOD_METHOD) {
                    value = sp[-1];
                    flags |= JS_PROP_HAS_VALUE | JS_PROP_HAS_WRITABLE | JS_PROP_WRITABLE;
                } else if (op_flags == OP_DEFINE_METHOD_GETTER) {
                    getter = sp[-1];
                    flags |= JS_PROP_HAS_GET;
                } else {
                    setter = sp[-1];
                    flags |= JS_PROP_HAS_SET;
                }
                ret = js_method_set_properties(ctx, sp[-1], atom, flags, obj);
                if (ret >= 0) {
                    ret = JS_DefineProperty(ctx, obj, atom, value,
                                            getter, setter, flags);
                }
                JS_FreeValue(ctx, sp[-1]);
                if (is_computed) {
                    JS_FreeAtom(ctx, atom);
                    JS_FreeValue(ctx, sp[-2]);
                }
                sp -= 1 + is_computed;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(define_method)
        WHALE_ALIAS(define_method_computed, define_method)

        WHALE_BEGIN(define_class)
        CASE(OP_define_class):
        CASE(OP_define_class_computed):
            {
                int class_flags;
                JSAtom atom;

                atom = get_u32(pc);
                class_flags = WHALE_IMM(pc[4]);
                pc += 5;
                if (js_op_define_class(ctx, sp, atom, class_flags,
                                       var_refs, sf,
                                       (opcode == OP_define_class_computed)) < 0)
                    goto exception;
            }
            BREAK;
        WHALE_END(define_class)
        WHALE_ALIAS(define_class_computed, define_class)

        WHALE_BEGIN(get_array_el)
        CASE(OP_get_array_el):
            {
                JSValue val;

                /* fast path: regular/typed array element by int index */
                if (likely(JS_VALUE_GET_TAG(sp[-2]) == JS_TAG_OBJECT &&
                           JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_INT)) {
                    JSObject *p = JS_VALUE_GET_OBJ(sp[-2]);
                    uint32_t idx = JS_VALUE_GET_INT(sp[-1]);
                    if (likely(p->class_id == JS_CLASS_ARRAY &&
                               idx < p->u.array.count)) {
                        val = js_dup(p->u.array.u.values[idx]);
                        JS_FreeValue(ctx, sp[-2]);
                        sp[-2] = val;
                        sp--;
                        BREAK;
                    }
                    if (js_get_fast_array_element(ctx, p, idx, &val)) {
                        JS_FreeValue(ctx, sp[-2]);
                        sp[-2] = val;
                        sp--;
                        BREAK;
                    }
                }
                sf->cur_pc = pc;
                val = JS_GetPropertyValue(ctx, sp[-2], sp[-1]);
                JS_FreeValue(ctx, sp[-2]);
                sp[-2] = val;
                sp--;
                if (unlikely(JS_IsException(val)))
                    goto exception;
            }
            BREAK;
        WHALE_END(get_array_el)

        WHALE_BEGIN(get_array_el2)
        CASE(OP_get_array_el2):
            {
                JSValue val;

                /* fast path: regular/typed array element by int index */
                if (likely(JS_VALUE_GET_TAG(sp[-2]) == JS_TAG_OBJECT &&
                           JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_INT)) {
                    JSObject *p = JS_VALUE_GET_OBJ(sp[-2]);
                    uint32_t idx = JS_VALUE_GET_INT(sp[-1]);
                    if (likely(p->class_id == JS_CLASS_ARRAY &&
                               idx < p->u.array.count)) {
                        sp[-1] = js_dup(p->u.array.u.values[idx]);
                        BREAK;
                    }
                    if (js_get_fast_array_element(ctx, p, idx, &val)) {
                        sp[-1] = val;
                        BREAK;
                    }
                }
                sf->cur_pc = pc;
                val = JS_GetPropertyValue(ctx, sp[-2], sp[-1]);
                sp[-1] = val;
                if (unlikely(JS_IsException(val)))
                    goto exception;
            }
            BREAK;
        WHALE_END(get_array_el2)

        WHALE_BEGIN(get_ref_value)
        CASE(OP_get_ref_value):
            {
                JSValue val;
                sf->cur_pc = pc;
                if (unlikely(JS_IsUndefined(sp[-2]))) {
                    JSAtom atom = JS_ValueToAtom(ctx, sp[-1]);
                    if (atom != JS_ATOM_NULL) {
                        JS_ThrowReferenceErrorNotDefined(ctx, atom);
                        JS_FreeAtom(ctx, atom);
                    }
                    goto exception;
                }
                val = JS_GetPropertyValue(ctx, sp[-2],
                                          js_dup(sp[-1]));
                if (unlikely(JS_IsException(val)))
                    goto exception;
                sp[0] = val;
                sp++;
            }
            BREAK;
        WHALE_END(get_ref_value)

        WHALE_BEGIN(get_super_value)
        CASE(OP_get_super_value):
            {
                JSValue val;
                JSAtom atom;
                sf->cur_pc = pc;
                atom = JS_ValueToAtom(ctx, sp[-1]);
                if (unlikely(atom == JS_ATOM_NULL))
                    goto exception;
                val = JS_GetPropertyInternal(ctx, sp[-2], atom, sp[-3], false);
                JS_FreeAtom(ctx, atom);
                if (unlikely(JS_IsException(val)))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                JS_FreeValue(ctx, sp[-2]);
                JS_FreeValue(ctx, sp[-3]);
                sp[-3] = val;
                sp -= 2;
            }
            BREAK;
        WHALE_END(get_super_value)

        WHALE_BEGIN(put_array_el)
        CASE(OP_put_array_el):
            {
                int ret;
                JSValue val;
                uint32_t idx;
                JSObject *p;

                val = sp[-1];
                if (likely(JS_VALUE_GET_TAG(sp[-2]) == JS_TAG_INT)) {
                    idx = JS_VALUE_GET_INT(sp[-2]);
                    if (likely(JS_VALUE_GET_TAG(sp[-3]) == JS_TAG_OBJECT)) {
                        p = JS_VALUE_GET_OBJ(sp[-3]);
                        if (likely(p->class_id == JS_CLASS_ARRAY &&
                                   idx < (uint32_t)p->u.array.count)) {
                            set_value(ctx, &p->u.array.u.values[idx], val);
                            JS_FreeValue(ctx, sp[-3]);
                            sp -= 3;
                            BREAK;
                        }
                        if (likely(p->class_id == JS_CLASS_ARRAY &&
                                   idx == (uint32_t)p->u.array.count &&
                                   p->fast_array &&
                                   p->extensible &&
                                   p->shape->proto == JS_VALUE_GET_OBJ(ctx->class_proto[JS_CLASS_ARRAY]) &&
                                   ctx->std_array_prototype)) {
                            /* fast path to add an element */
                            uint32_t array_len;
                            if (likely(JS_VALUE_GET_TAG(p->prop[0].u.value) == JS_TAG_INT)) {
                                uint32_t new_len = idx + 1;
                                array_len = JS_VALUE_GET_INT(p->prop[0].u.value);
                                if (likely(new_len <= p->u.array.u1.size)) {
                                    p->u.array.u.values[idx] = val;
                                    p->u.array.count = new_len;
                                    if (new_len > array_len)
                                        p->prop[0].u.value = js_int32(new_len);
                                    JS_FreeValue(ctx, sp[-3]);
                                    sp -= 3;
                                    BREAK;
                                }
                            }
                        }
                    }
                }
                sf->cur_pc = pc;
                ret = JS_SetPropertyValue(ctx, sp[-3], sp[-2], sp[-1], JS_PROP_THROW_STRICT);
                JS_FreeValue(ctx, sp[-3]);
                sp -= 3;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(put_array_el)

        WHALE_BEGIN(put_ref_value)
        CASE(OP_put_ref_value):
            {
                int ret, flags;
                sf->cur_pc = pc;
                flags = JS_PROP_THROW_STRICT;
                if (unlikely(JS_IsUndefined(sp[-3]))) {
                    if (is_strict_mode(ctx)) {
                        JSAtom atom = JS_ValueToAtom(ctx, sp[-2]);
                        if (atom != JS_ATOM_NULL) {
                            JS_ThrowReferenceErrorNotDefined(ctx, atom);
                            JS_FreeAtom(ctx, atom);
                        }
                        goto exception;
                    } else {
                        sp[-3] = js_dup(ctx->global_obj);
                    }
                } else {
                    if (is_strict_mode(ctx))
                        flags |= JS_PROP_NO_ADD;
                }
                ret = JS_SetPropertyValue(ctx, sp[-3], sp[-2], sp[-1], flags);
                JS_FreeValue(ctx, sp[-3]);
                sp -= 3;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(put_ref_value)

        WHALE_BEGIN(put_super_value)
        CASE(OP_put_super_value):
            {
                int ret;
                JSAtom atom;
                sf->cur_pc = pc;
                if (JS_VALUE_GET_TAG(sp[-3]) != JS_TAG_OBJECT) {
                    JS_ThrowTypeErrorNotAnObject(ctx);
                    goto exception;
                }
                atom = JS_ValueToAtom(ctx, sp[-2]);
                if (unlikely(atom == JS_ATOM_NULL))
                    goto exception;
                ret = JS_SetPropertyInternal2(ctx,
                                              sp[-3], atom,
                                              sp[-1], sp[-4],
                                              JS_PROP_THROW_STRICT);
                JS_FreeAtom(ctx, atom);
                JS_FreeValue(ctx, sp[-4]);
                JS_FreeValue(ctx, sp[-3]);
                JS_FreeValue(ctx, sp[-2]);
                sp -= 4;
                if (ret < 0)
                    goto exception;
            }
            BREAK;
        WHALE_END(put_super_value)

        WHALE_BEGIN(define_array_el)
        CASE(OP_define_array_el):
            {
                int ret;
                ret = JS_DefinePropertyValueValue(ctx, sp[-3], js_dup(sp[-2]), sp[-1],
                                                  JS_PROP_C_W_E | JS_PROP_THROW);
                sp -= 1;
                if (unlikely(ret < 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(define_array_el)

        WHALE_BEGIN(append)
        CASE(OP_append):    /* array pos enumobj -- array pos */
            {
                sf->cur_pc = pc;
                if (js_append_enumerate(ctx, sp))
                    goto exception;
                JS_FreeValue(ctx, *--sp);
            }
            BREAK;
        WHALE_END(append)

        WHALE_BEGIN(copy_data_properties)
        CASE(OP_copy_data_properties):    /* target source excludeList */
            {
                /* stack offsets (-1 based):
                   2 bits for target,
                   3 bits for source,
                   2 bits for exclusionList */
                int mask;

                mask = WHALE_READ8();
                sf->cur_pc = pc;
                if (JS_CopyDataProperties(ctx, sp[-1 - (mask & 3)],
                                          sp[-1 - ((mask >> 2) & 7)],
                                          sp[-1 - ((mask >> 5) & 7)], 0))
                    goto exception;
            }
            BREAK;
        WHALE_END(copy_data_properties)

        WHALE_BEGIN(add)
        CASE(OP_add):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    int64_t r;
                    r = (int64_t)JS_VALUE_GET_INT(op1) + JS_VALUE_GET_INT(op2);
                    if (unlikely(r < INT32_MIN || r > INT32_MAX))
                        sp[-2] = js_float64(r);
                    else
                        sp[-2] = js_int32(r);
                    sp--;
                } else if (JS_VALUE_IS_BOTH_FLOAT(op1, op2)) {
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_float64(JS_VALUE_GET_FLOAT64(op1) +
                                        JS_VALUE_GET_FLOAT64(op2));
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op1)) ||
                           JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op2))) {
                    /* mixed int/float; the BOTH_FLOAT fast path above is unchanged */
                    double d1, d2;
                    if (!js_arith_to_float64(op1, &d1) ||
                        !js_arith_to_float64(op2, &d2))
                        goto add_slow_case;
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_float64(d1 + d2);
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else {
                add_slow_case:
                    sf->cur_pc = pc;
                    if (js_add_slow(ctx, sp))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(add)

        WHALE_BEGIN(add_loc)
        CASE(OP_add_loc):
            {
                JSValue *pv;
                int idx;
                idx = WHALE_IMM(*pc);
                pc += 1;

                pv = &var_buf[idx];
                if (likely(JS_VALUE_IS_BOTH_INT(*pv, sp[-1]))) {
                    int64_t r;
                    r = (int64_t)JS_VALUE_GET_INT(*pv) +
                        JS_VALUE_GET_INT(sp[-1]);
                    if (unlikely((int)r != r))
                        *pv = __JS_NewFloat64((double)r);
                    else
                        *pv = js_int32(r);
                    sp--;
                } else if (JS_VALUE_GET_TAG(*pv) == JS_TAG_STRING) {
                    JSValue op1;
                    op1 = sp[-1];
                    sp--;
                    sf->cur_pc = pc;
                    op1 = JS_ToPrimitiveFree(ctx, op1, HINT_NONE);
                    if (JS_IsException(op1))
                        goto exception;
                    op1 = JS_ConcatString(ctx, js_dup(*pv), op1);
                    if (JS_IsException(op1))
                        goto exception;
                    set_value(ctx, pv, op1);
                } else {
                    JSValue ops[2];
                    /* In case of exception, js_add_slow frees ops[0]
                       and ops[1], so we must duplicate *pv */
                    sf->cur_pc = pc;
                    ops[0] = js_dup(*pv);
                    ops[1] = sp[-1];
                    sp--;
                    if (js_add_slow(ctx, ops + 2))
                        goto exception;
                    set_value(ctx, pv, ops[0]);
                }
            }
            BREAK;
        WHALE_END(add_loc)

        WHALE_BEGIN(sub)
        CASE(OP_sub):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    int64_t r;
                    r = (int64_t)JS_VALUE_GET_INT(op1) - JS_VALUE_GET_INT(op2);
                    if (unlikely((int)r != r))
                        sp[-2] = __JS_NewFloat64((double)r);
                    else
                        sp[-2] = js_int32(r);
                    sp--;
                } else if (JS_VALUE_IS_BOTH_FLOAT(op1, op2)) {
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_float64(JS_VALUE_GET_FLOAT64(op1) -
                                        JS_VALUE_GET_FLOAT64(op2));
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op1)) ||
                           JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op2))) {
                    /* mixed int/float; the BOTH_FLOAT fast path above is unchanged */
                    double d1, d2;
                    if (!js_arith_to_float64(op1, &d1) ||
                        !js_arith_to_float64(op2, &d2))
                        goto binary_arith_slow;
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_float64(d1 - d2);
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else {
                    goto binary_arith_slow;
                }
            }
            BREAK;
        CASE(OP_mul):
            {
                JSValue op1, op2;
                double d;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    int32_t v1, v2;
                    int64_t r;
                    v1 = JS_VALUE_GET_INT(op1);
                    v2 = JS_VALUE_GET_INT(op2);
                    r = (int64_t)v1 * v2;
                    if (unlikely((int)r != r)) {
                        d = (double)r;
                        goto mul_fp_res;
                    }
                    /* need to test zero case for -0 result */
                    if (unlikely(r == 0 && (v1 | v2) < 0)) {
                        d = -0.0;
                        goto mul_fp_res;
                    }
                    sp[-2] = js_int32(r);
                    sp--;
                } else if (JS_VALUE_IS_BOTH_FLOAT(op1, op2)) {
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    d = JS_VALUE_GET_FLOAT64(op1) * JS_VALUE_GET_FLOAT64(op2);
                    JS_X87_FPCW_RESTORE(fpcw);
                mul_fp_res:
                    sp[-2] = js_float64(d);
                    sp--;
                } else if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op1)) ||
                           JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op2))) {
                    /* mixed int/float; the BOTH_FLOAT fast path above is unchanged */
                    double d1, d2;
                    if (!js_arith_to_float64(op1, &d1) ||
                        !js_arith_to_float64(op2, &d2))
                        goto binary_arith_slow;
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    d = d1 * d2;
                    JS_X87_FPCW_RESTORE(fpcw);
                    goto mul_fp_res;
                } else {
                    goto binary_arith_slow;
                }
            }
            BREAK;
        CASE(OP_div):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    int v1, v2;
                    v1 = JS_VALUE_GET_INT(op1);
                    v2 = JS_VALUE_GET_INT(op2);
                    sp[-2] = js_number((double)v1 / (double)v2);
                    sp--;
                } else if (JS_VALUE_IS_BOTH_FLOAT(op1, op2)) {
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_number(JS_VALUE_GET_FLOAT64(op1) /
                                       JS_VALUE_GET_FLOAT64(op2));
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op1)) ||
                           JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(op2))) {
                    /* mixed int/float; the BOTH_FLOAT fast path above is unchanged */
                    double d1, d2;
                    if (!js_arith_to_float64(op1, &d1) ||
                        !js_arith_to_float64(op2, &d2))
                        goto binary_arith_slow;
                    JS_X87_FPCW_SAVE_AND_ADJUST(fpcw);
                    sp[-2] = js_number(d1 / d2);
                    JS_X87_FPCW_RESTORE(fpcw);
                    sp--;
                } else {
                    goto binary_arith_slow;
                }
            }
            BREAK;
        CASE(OP_mod):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    int v1, v2, r;
                    v1 = JS_VALUE_GET_INT(op1);
                    v2 = JS_VALUE_GET_INT(op2);
                    /* We must avoid v2 = 0, v1 = INT32_MIN and v2 =
                       -1 and the cases where the result is -0. */
                    if (unlikely(v1 < 0 || v2 <= 0))
                        goto binary_arith_slow;
                    r = v1 % v2;
                    sp[-2] = js_int32(r);
                    sp--;
                } else {
                    goto binary_arith_slow;
                }
            }
            BREAK;
        CASE(OP_pow):
        binary_arith_slow:
            sf->cur_pc = pc;
            if (js_binary_arith_slow(ctx, sp, opcode))
                goto exception;
            sp--;
            BREAK;
        WHALE_END(sub)
        WHALE_ALIAS(mul, sub)
        WHALE_ALIAS(div, sub)
        WHALE_ALIAS(mod, sub)
        WHALE_ALIAS(pow, sub)

        WHALE_BEGIN(plus)
        CASE(OP_plus):
            {
                JSValue op1;
                uint32_t tag;
                op1 = sp[-1];
                tag = JS_VALUE_GET_TAG(op1);
                if (tag == JS_TAG_INT || JS_TAG_IS_FLOAT64(tag)) {
                } else {
                    sf->cur_pc = pc;
                    if (js_unary_arith_slow(ctx, sp, opcode))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(plus)

        WHALE_BEGIN(neg)
        CASE(OP_neg):
            {
                JSValue op1;
                uint32_t tag;
                int val;
                double d;
                op1 = sp[-1];
                tag = JS_VALUE_GET_TAG(op1);
                if (tag == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    /* Note: -0 cannot be expressed as integer */
                    if (unlikely(val == 0)) {
                        d = -0.0;
                        goto neg_fp_res;
                    }
                    if (unlikely(val == INT32_MIN)) {
                        d = -(double)val;
                        goto neg_fp_res;
                    }
                    sp[-1] = js_int32(-val);
                } else if (JS_TAG_IS_FLOAT64(tag)) {
                    d = -JS_VALUE_GET_FLOAT64(op1);
                neg_fp_res:
                    sp[-1] = js_float64(d);
                } else {
                    sf->cur_pc = pc;
                    if (js_unary_arith_slow(ctx, sp, opcode))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(neg)

        WHALE_BEGIN(inc)
        CASE(OP_inc):
            {
                JSValue op1;
                int val;
                op1 = sp[-1];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MAX))
                        goto inc_slow;
                    sp[-1] = js_int32(val + 1);
                } else {
                inc_slow:
                    sf->cur_pc = pc;
                    if (js_unary_arith_slow(ctx, sp, opcode))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(inc)

        WHALE_BEGIN(dec)
        CASE(OP_dec):
            {
                JSValue op1;
                int val;
                op1 = sp[-1];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MIN))
                        goto dec_slow;
                    sp[-1] = js_int32(val - 1);
                } else {
                dec_slow:
                    sf->cur_pc = pc;
                    if (js_unary_arith_slow(ctx, sp, opcode))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(dec)

        WHALE_BEGIN(post_inc)
        CASE(OP_post_inc):
            {
                JSValue op1;
                int val;
                op1 = sp[-1];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MAX))
                        goto post_inc_slow;
                    sp[0] = js_int32(val + 1);
                } else {
                post_inc_slow:
                    sf->cur_pc = pc;
                    if (js_post_inc_slow(ctx, sp, opcode))
                        goto exception;
                }
                sp++;
            }
            BREAK;
        WHALE_END(post_inc)

        WHALE_BEGIN(post_dec)
        CASE(OP_post_dec):
            {
                JSValue op1;
                int val;
                op1 = sp[-1];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MIN))
                        goto post_dec_slow;
                    sp[0] = js_int32(val - 1);
                } else {
                post_dec_slow:
                    sf->cur_pc = pc;
                    if (js_post_inc_slow(ctx, sp, opcode))
                        goto exception;
                }
                sp++;
            }
            BREAK;
        WHALE_END(post_dec)

        WHALE_BEGIN(inc_loc)
        CASE(OP_inc_loc):
            {
                JSValue op1;
                int val;
                int idx;
                idx = WHALE_IMM(*pc);
                pc += 1;

                op1 = var_buf[idx];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MAX))
                        goto inc_loc_slow;
                    var_buf[idx] = js_int32(val + 1);
                } else {
                inc_loc_slow:
                    sf->cur_pc = pc;
                    /* must duplicate otherwise the variable value may
                       be destroyed before JS code accesses it */
                    op1 = js_dup(op1);
                    if (js_unary_arith_slow(ctx, &op1 + 1, OP_inc))
                        goto exception;
                    set_value(ctx, &var_buf[idx], op1);
                }
            }
            BREAK;
        WHALE_END(inc_loc)

        WHALE_BEGIN(dec_loc)
        CASE(OP_dec_loc):
            {
                JSValue op1;
                int val;
                int idx;
                idx = WHALE_IMM(*pc);
                pc += 1;

                op1 = var_buf[idx];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    val = JS_VALUE_GET_INT(op1);
                    if (unlikely(val == INT32_MIN))
                        goto dec_loc_slow;
                    var_buf[idx] = js_int32(val - 1);
                } else {
                dec_loc_slow:
                    sf->cur_pc = pc;
                    /* must duplicate otherwise the variable value may
                       be destroyed before JS code accesses it */
                    op1 = js_dup(op1);
                    if (js_unary_arith_slow(ctx, &op1 + 1, OP_dec))
                        goto exception;
                    set_value(ctx, &var_buf[idx], op1);
                }
            }
            BREAK;
        WHALE_END(dec_loc)

        WHALE_BEGIN(not)
        CASE(OP_not):
            {
                JSValue op1;
                op1 = sp[-1];
                if (JS_VALUE_GET_TAG(op1) == JS_TAG_INT) {
                    sp[-1] = js_int32(~JS_VALUE_GET_INT(op1));
                } else {
                    sf->cur_pc = pc;
                    if (js_not_slow(ctx, sp))
                        goto exception;
                }
            }
            BREAK;
        WHALE_END(not)

        WHALE_BEGIN(shl)
        CASE(OP_shl):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    uint32_t v1, v2;
                    v1 = JS_VALUE_GET_INT(op1);
                    v2 = JS_VALUE_GET_INT(op2) & 0x1f;
                    sp[-2] = js_int32(v1 << v2);
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_binary_logic_slow(ctx, sp, opcode))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(shl)

        WHALE_BEGIN(shr)
        CASE(OP_shr):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    uint32_t v2;
                    v2 = JS_VALUE_GET_INT(op2);
                    v2 &= 0x1f;
                    sp[-2] = js_uint32((uint32_t)JS_VALUE_GET_INT(op1) >> v2);
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_shr_slow(ctx, sp))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(shr)

        WHALE_BEGIN(sar)
        CASE(OP_sar):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    uint32_t v2;
                    v2 = JS_VALUE_GET_INT(op2);
                    if (unlikely(v2 > 0x1f)) {
                        v2 &= 0x1f;
                    }
                    sp[-2] = js_int32((int)JS_VALUE_GET_INT(op1) >> v2);
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_binary_logic_slow(ctx, sp, opcode))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(sar)

        WHALE_BEGIN(and)
        CASE(OP_and):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    sp[-2] = js_int32(JS_VALUE_GET_INT(op1) & JS_VALUE_GET_INT(op2));
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_binary_logic_slow(ctx, sp, opcode))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(and)

        WHALE_BEGIN(or)
        CASE(OP_or):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    sp[-2] = js_int32(JS_VALUE_GET_INT(op1) | JS_VALUE_GET_INT(op2));
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_binary_logic_slow(ctx, sp, opcode))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(or)

        WHALE_BEGIN(xor)
        CASE(OP_xor):
            {
                JSValue op1, op2;
                op1 = sp[-2];
                op2 = sp[-1];
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {
                    sp[-2] = js_int32(JS_VALUE_GET_INT(op1) ^ JS_VALUE_GET_INT(op2));
                    sp--;
                } else {
                    sf->cur_pc = pc;
                    if (js_binary_logic_slow(ctx, sp, opcode))
                        goto exception;
                    sp--;
                }
            }
            BREAK;
        WHALE_END(xor)

#define OP_CMP(opcode, binary_op, slow_call)              \
            CASE(opcode):                                 \
                {                                         \
                JSValue op1, op2;                         \
                op1 = sp[-2];                             \
                op2 = sp[-1];                                   \
                if (likely(JS_VALUE_IS_BOTH_INT(op1, op2))) {           \
                    sp[-2] = js_bool(JS_VALUE_GET_INT(op1) binary_op JS_VALUE_GET_INT(op2)); \
                    sp--;                                               \
                } else {                                                \
                    sf->cur_pc = pc;                                    \
                    if (slow_call)                                      \
                        goto exception;                                 \
                    sp--;                                               \
                }                                                       \
                }                                                       \
            BREAK

        WHALE_BEGIN(lt)
            OP_CMP(OP_lt, <, js_relational_slow(ctx, sp, opcode));
        WHALE_END(lt)

        WHALE_BEGIN(lte)
            OP_CMP(OP_lte, <=, js_relational_slow(ctx, sp, opcode));
        WHALE_END(lte)

        WHALE_BEGIN(gt)
            OP_CMP(OP_gt, >, js_relational_slow(ctx, sp, opcode));
        WHALE_END(gt)

        WHALE_BEGIN(gte)
            OP_CMP(OP_gte, >=, js_relational_slow(ctx, sp, opcode));
        WHALE_END(gte)

        WHALE_BEGIN(eq)
            OP_CMP(OP_eq, ==, js_eq_slow(ctx, sp, 0));
        WHALE_END(eq)

        WHALE_BEGIN(neq)
            OP_CMP(OP_neq, !=, js_eq_slow(ctx, sp, 1));
        WHALE_END(neq)

        WHALE_BEGIN(strict_eq)
            OP_CMP(OP_strict_eq, ==, js_strict_eq_slow(ctx, sp, 0));
        WHALE_END(strict_eq)

        WHALE_BEGIN(strict_neq)
            OP_CMP(OP_strict_neq, !=, js_strict_eq_slow(ctx, sp, 1));
        WHALE_END(strict_neq)
#undef OP_CMP

        WHALE_BEGIN(in)
        CASE(OP_in):
            sf->cur_pc = pc;
            if (js_operator_in(ctx, sp))
                goto exception;
            sp--;
            BREAK;
        WHALE_END(in)

        WHALE_BEGIN(private_in)
        CASE(OP_private_in):
            if (js_operator_private_in(ctx, sp))
                goto exception;
            sp--;
            BREAK;
        WHALE_END(private_in)

        WHALE_BEGIN(instanceof)
        CASE(OP_instanceof):
            sf->cur_pc = pc;
            if (js_operator_instanceof(ctx, sp))
                goto exception;
            sp--;
            BREAK;
        WHALE_END(instanceof)

        WHALE_BEGIN(typeof)
        CASE(OP_typeof):
            {
                JSValue op1;
                JSAtom atom;

                op1 = sp[-1];
                atom = js_operator_typeof(ctx, op1);
                JS_FreeValue(ctx, op1);
                sp[-1] = JS_AtomToString(ctx, atom);
            }
            BREAK;
        WHALE_END(typeof)

        WHALE_BEGIN(delete)
        CASE(OP_delete):
            sf->cur_pc = pc;
            if (js_operator_delete(ctx, sp))
                goto exception;
            sp--;
            BREAK;
        WHALE_END(delete)

        WHALE_BEGIN(delete_var)
        CASE(OP_delete_var):
            {
                JSAtom atom;
                int ret;

                atom = get_u32(pc);
                pc += 4;

                sf->cur_pc = pc;
                ret = JS_DeleteGlobalVar(ctx, atom);
                if (unlikely(ret < 0))
                    goto exception;
                *sp++ = js_bool(ret);
            }
            BREAK;
        WHALE_END(delete_var)

        WHALE_BEGIN(to_object)
        CASE(OP_to_object):
            if (JS_VALUE_GET_TAG(sp[-1]) != JS_TAG_OBJECT) {
                sf->cur_pc = pc;
                ret_val = JS_ToObject(ctx, sp[-1]);
                if (JS_IsException(ret_val))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = ret_val;
            }
            BREAK;
        WHALE_END(to_object)

        WHALE_BEGIN(to_propkey)
        CASE(OP_to_propkey):
            switch (JS_VALUE_GET_TAG(sp[-1])) {
            case JS_TAG_INT:
            case JS_TAG_STRING:
            case JS_TAG_SYMBOL:
                break;
            default:
                sf->cur_pc = pc;
                ret_val = JS_ToPropertyKey(ctx, sp[-1]);
                if (JS_IsException(ret_val))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = ret_val;
                break;
            }
            BREAK;
        WHALE_END(to_propkey)

        WHALE_BEGIN(to_propkey2)
        CASE(OP_to_propkey2):
            /* must be tested first */
            if (unlikely(JS_IsUndefined(sp[-2]) || JS_IsNull(sp[-2]))) {
                JS_ThrowTypeError(ctx, "value has no property");
                goto exception;
            }
            switch (JS_VALUE_GET_TAG(sp[-1])) {
            case JS_TAG_INT:
            case JS_TAG_STRING:
            case JS_TAG_SYMBOL:
                break;
            default:
                sf->cur_pc = pc;
                ret_val = JS_ToPropertyKey(ctx, sp[-1]);
                if (JS_IsException(ret_val))
                    goto exception;
                JS_FreeValue(ctx, sp[-1]);
                sp[-1] = ret_val;
                break;
            }
            BREAK;
        WHALE_END(to_propkey2)

        WHALE_BEGIN(with_get_var)
        CASE(OP_with_get_var):
        CASE(OP_with_put_var):
        CASE(OP_with_delete_var):
        CASE(OP_with_make_ref):
        CASE(OP_with_get_ref):
        CASE(OP_with_get_ref_undef):
            {
                JSAtom atom;
                int32_t diff;
                JSValue obj, val;
                int ret, is_with;
                atom = get_u32(pc);
                diff = (int32_t)WHALE_IMM(get_u32(pc + 4));
                is_with = WHALE_EXTRA(pc[8]);
                pc += 9;
                sf->cur_pc = pc;

                obj = sp[-1];
                ret = JS_HasProperty(ctx, obj, atom);
                if (unlikely(ret < 0))
                    goto exception;
                if (ret) {
                    if (is_with) {
                        ret = js_has_unscopable(ctx, obj, atom);
                        if (unlikely(ret < 0))
                            goto exception;
                        if (ret)
                            goto no_with;
                    }
                    switch (opcode) {
                    case OP_with_get_var:
                        val = JS_GetProperty(ctx, obj, atom);
                        if (unlikely(JS_IsException(val)))
                            goto exception;
                        set_value(ctx, &sp[-1], val);
                        break;
                    case OP_with_put_var:
                        /* XXX: check if strict mode */
                        ret = JS_SetPropertyInternal(ctx, obj, atom, sp[-2],
                                                     JS_PROP_THROW_STRICT);
                        JS_FreeValue(ctx, sp[-1]);
                        sp -= 2;
                        if (unlikely(ret < 0))
                            goto exception;
                        break;
                    case OP_with_delete_var:
                        ret = JS_DeleteProperty(ctx, obj, atom, 0);
                        if (unlikely(ret < 0))
                            goto exception;
                        JS_FreeValue(ctx, sp[-1]);
                        sp[-1] = js_bool(ret);
                        break;
                    case OP_with_make_ref:
                        /* produce a pair object/propname on the stack */
                        *sp++ = JS_AtomToValue(ctx, atom);
                        break;
                    case OP_with_get_ref:
                        /* produce a pair object/method on the stack */
                        val = JS_GetProperty(ctx, obj, atom);
                        if (unlikely(JS_IsException(val)))
                            goto exception;
                        *sp++ = val;
                        break;
                    case OP_with_get_ref_undef:
                        /* produce a pair undefined/function on the stack */
                        val = JS_GetProperty(ctx, obj, atom);
                        if (unlikely(JS_IsException(val)))
                            goto exception;
                        JS_FreeValue(ctx, sp[-1]);
                        sp[-1] = JS_UNDEFINED;
                        *sp++ = val;
                        break;
                    }
                    pc += diff - 5;
                } else {
                no_with:
                    /* if not jumping, drop the object argument */
                    JS_FreeValue(ctx, sp[-1]);
                    sp--;
                }
            }
            BREAK;
        WHALE_END(with_get_var)
        WHALE_ALIAS(with_put_var, with_get_var)
        WHALE_ALIAS(with_delete_var, with_get_var)
        WHALE_ALIAS(with_make_ref, with_get_var)
        WHALE_ALIAS(with_get_ref, with_get_var)
        WHALE_ALIAS(with_get_ref_undef, with_get_var)

        WHALE_BEGIN(await)
        CASE(OP_await):
            ret_val = js_int32(FUNC_RET_AWAIT);
            goto done_generator;
        WHALE_END(await)

        WHALE_BEGIN(yield)
        CASE(OP_yield):
            ret_val = js_int32(FUNC_RET_YIELD);
            goto done_generator;
        WHALE_END(yield)

        WHALE_BEGIN(yield_star)
        CASE(OP_yield_star):
        CASE(OP_async_yield_star):
            ret_val = js_int32(FUNC_RET_YIELD_STAR);
            goto done_generator;
        WHALE_END(yield_star)
        WHALE_ALIAS(async_yield_star, yield_star)

        WHALE_BEGIN(return_async)
        CASE(OP_return_async):
        CASE(OP_initial_yield):
            ret_val = JS_UNDEFINED;
            goto done_generator;
        WHALE_END(return_async)
        WHALE_ALIAS(initial_yield, return_async)

        WHALE_BEGIN(nop)
        CASE(OP_nop):
            BREAK;
        WHALE_END(nop)

        WHALE_BEGIN(is_undefined_or_null)
        CASE(OP_is_undefined_or_null):
            if (JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_UNDEFINED ||
                JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_NULL) {
                goto set_true;
            } else {
                goto free_and_set_false;
            }
        CASE(OP_is_undefined):
            if (JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_UNDEFINED) {
                goto set_true;
            } else {
                goto free_and_set_false;
            }
        CASE(OP_is_null):
            if (JS_VALUE_GET_TAG(sp[-1]) == JS_TAG_NULL) {
                goto set_true;
            } else {
                goto free_and_set_false;
            }
            /* XXX: could merge to a single opcode */
        CASE(OP_typeof_is_undefined):
            /* different from OP_is_undefined because of isHTMLDDA */
            if (js_operator_typeof(ctx, sp[-1]) == JS_ATOM_undefined) {
                goto free_and_set_true;
            } else {
                goto free_and_set_false;
            }
        CASE(OP_typeof_is_function):
            if (js_operator_typeof(ctx, sp[-1]) == JS_ATOM_function) {
                goto free_and_set_true;
            } else {
                goto free_and_set_false;
            }
        free_and_set_true:
            JS_FreeValue(ctx, sp[-1]);
        set_true:
            sp[-1] = JS_TRUE;
            BREAK;
        free_and_set_false:
            JS_FreeValue(ctx, sp[-1]);
            sp[-1] = JS_FALSE;
            BREAK;
        WHALE_END(is_undefined_or_null)
        WHALE_ALIAS(is_undefined, is_undefined_or_null)
        WHALE_ALIAS(is_null, is_undefined_or_null)
        WHALE_ALIAS(typeof_is_undefined, is_undefined_or_null)
        WHALE_ALIAS(typeof_is_function, is_undefined_or_null)
