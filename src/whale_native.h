/* Shared by the engine, the C writer and the host linker. The ABI uses
   pointers to JSValue cells so calls work with both PE and ELF conventions. */
#ifndef WHALE_NATIVE_H
#define WHALE_NATIVE_H

#define WHALE_BINARY_API(X)                                                \
    X(int, whale_js_add, (void *, void *, unsigned))                        \
    X(int, whale_js_sub, (void *, void *, unsigned))                        \
    X(int, whale_js_mul, (void *, void *, unsigned))                        \
    X(int, whale_js_div, (void *, void *, unsigned))                        \
    X(int, whale_js_lt, (void *, void *, unsigned))                         \
    X(int, whale_js_lte, (void *, void *, unsigned))                        \
    X(int, whale_js_gt, (void *, void *, unsigned))                         \
    X(int, whale_js_gte, (void *, void *, unsigned))                        \
    X(int, whale_js_eq, (void *, void *, unsigned))                         \
    X(int, whale_js_neq, (void *, void *, unsigned))                        \
    X(int, whale_js_strict_eq, (void *, void *, unsigned))                  \
    X(int, whale_js_strict_neq, (void *, void *, unsigned))

#define WHALE_NATIVE_API(X)                                                \
    WHALE_BINARY_API(X)                                                     \
    X(int, whale_js_mod, (void *, void *, unsigned))                        \
    X(int, whale_js_shr, (void *, void *, unsigned))                        \
    X(int, whale_js_or, (void *, void *, unsigned))                         \
    X(int, whale_js_xor, (void *, void *, unsigned))                        \
    X(int, whale_js_and, (void *, void *, unsigned))                        \
    X(int, whale_js_instanceof, (void *, void *, unsigned))                 \
    X(int, whale_js_neg, (void *, void *, unsigned))                        \
    X(int, whale_js_inc, (void *, void *, unsigned))                        \
    X(int, whale_js_dec, (void *, void *, unsigned))                        \
    X(int, whale_js_post_inc, (void *, void *, unsigned))                   \
    X(int, whale_js_post_dec, (void *, void *, unsigned))                   \
    X(int, whale_literal, (void *, void *, unsigned))                       \
    X(int, whale_object, (void *, void *))                                  \
    X(int, whale_array, (void *, void *, unsigned))                         \
    X(int, whale_element, (void *, void *, unsigned, int))                 \
    X(int, whale_set_element, (void *, void *, unsigned))                  \
    X(int, whale_length, (void *, void *, unsigned))                       \
    X(int, whale_construct, (void *, void *, unsigned, unsigned))          \
    X(int, whale_throw_value, (void *, void *, unsigned, unsigned))        \
    X(int, whale_iterate, (void *, void *, unsigned, int))                 \
    X(int, whale_advance, (void *, void *, unsigned, int))                 \
    X(int, whale_close_iterator, (void *, void *, unsigned))               \
    X(int, whale_method, (void *, void *, unsigned, unsigned))             \
    X(void, whale_slots, (void *, void **))                                \
    X(void, whale_live, (void *, unsigned))                                \
    X(int, whale_raise, (void *, unsigned, unsigned))                      \
    X(int, whale_finish, (void *, unsigned, unsigned, void *, int))        \
    X(void, whale_retain, (void *))                                         \
    X(void, whale_release, (void *, void *))                                \
    X(void, whale_assign, (void *, void *, void *, int))                   \
    X(void *, whale_capture, (void *, unsigned))                           \
    X(int, whale_truth, (void *, void *))                                   \
    X(int, whale_poll, (void *))                                            \
    X(int, whale_this, (void *, void *))                                    \
    X(int, whale_closure, (void *, void *, unsigned))                      \
    X(int, whale_js_call, (void *, void *, unsigned, int, unsigned))        \
    X(int, whale_property, (void *, void *, unsigned, int))                \
    X(int, whale_store_property, (void *, void *, unsigned, int))          \
    X(int, whale_global, (void *, void *, unsigned, int))                  \
    X(int, whale_set_global, (void *, void *, unsigned, int))              \
    X(int, whale_check_declaration, (void *, unsigned, unsigned))          \
    X(int, whale_declare, (void *, unsigned, unsigned))                    \
    X(int, whale_declare_function, (void *, void *, unsigned, unsigned))   \
    X(int, whale_tdz, (void *, unsigned, int))

#define WHALE_DECLARE_NATIVE(ret, name, args) ret name args;
WHALE_NATIVE_API(WHALE_DECLARE_NATIVE)
#undef WHALE_DECLARE_NATIVE
#endif
