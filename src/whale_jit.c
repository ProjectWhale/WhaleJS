/*
 * WhaleJS: JIT code generation (TinyCC backend)
 *
 * This is the whole code generator, kept in its own translation unit so that
 * editing it rebuilds ~600 lines instead of all of quickjs.c. It knows nothing
 * about quickjs internals: the engine hands it a JSWhaleFuncInfo, and the few
 * internal services it needs come through the small JS_Whale* wrappers that
 * quickjs.c exports.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "cutils.h"
#include "quickjs.h"
#include "whale_dbg.h"
#include "whale_jit.h"
#include "whalejs.h"
#include "whale_jit_lock.h"

/* ---- process-global JIT compile lock -----------------------------------
   TinyCC's state and the generator's scratch buffers are process-global
   singletons, so every public entry that touches them is serialized here. The
   lock is recursive: an entry may call a lower-level entry on the same thread.
   in_compile is per-thread and rejects a nested compile attempt, which the
   single TCCState cannot support. */
static _Thread_local int whale_jit_lock_depth;
static _Thread_local int whale_jit_in_compile;

#if JS_HAVE_THREADS
static js_mutex_t whale_jit_lock_mutex;
static js_once_t whale_jit_lock_once = JS_ONCE_INIT;

static void whale_jit_lock_init(void)
{
    js_mutex_init(&whale_jit_lock_mutex);
}

void JS_WhaleJitLock(void)
{
    js_once(&whale_jit_lock_once, whale_jit_lock_init);
    if (whale_jit_lock_depth++ == 0)
        js_mutex_lock(&whale_jit_lock_mutex);
}

void JS_WhaleJitUnlock(void)
{
    if (--whale_jit_lock_depth == 0)
        js_mutex_unlock(&whale_jit_lock_mutex);
}
#else
void JS_WhaleJitLock(void)
{
    whale_jit_lock_depth++;
}

void JS_WhaleJitUnlock(void)
{
    whale_jit_lock_depth--;
}
#endif

int JS_WhaleJitCompileEnter(void)
{
    JS_WhaleJitLock();
    if (whale_jit_in_compile) {
        JS_WhaleJitUnlock();
        return 0;
    }
    whale_jit_in_compile = 1;
    return 1;
}

void JS_WhaleJitCompileLeave(void)
{
    whale_jit_in_compile = 0;
    JS_WhaleJitUnlock();
}

int JS_WhaleJitInCompile(void)
{
    return whale_jit_in_compile;
}
#ifdef WHALE_JIT_AVAILABLE
#include "libtcc.h"

/* implemented inside the TinyCC translation unit (src/tcc/whale_tcc_iface.c) */
int JS_WhaleTccProbe(void);
void JS_WhaleTccClearRuntimeMain(struct TCCState *s);
/* Bumped by tcc_relocate(); see JS_WhaleJitGeneration. */
extern unsigned tcc_reloc_generation;
void JS_WhaleTokPush(int t, double val);
/* the generator folds expressions in a workspace it owns and then hands the
   linearised token stream to the parser through Commit() */
void JS_WhaleTokSink(int *tok, double *num, int cap);
/* The sink owns no buffers: it appends through the pointers above. When it runs
   out it asks the generator to grow them, which reallocs and then calls Move. */
void JS_WhaleTokSinkSetGrow(int (*grow)(int need));
void JS_WhaleTokSinkMove(int *tok, double *num, int cap);
int  JS_WhaleTokSinkLen(void);
int  JS_WhaleTokSinkOverflowed(void);
void JS_WhaleTokSinkTruncate(int n);
void JS_WhaleTokCommit(int *tok, double *num, int n);
/* 1 when the workspace ran out while this stream was being built. A truncated
   stream is missing tokens from the middle of an expression, so the C that
   comes out does not mean what the generator said - it has to be a refusal,
   not a compile. Cleared by JS_WhaleTokSink(). */
int  JS_WhaleTokSinkOverflowed(void);
extern _Thread_local int whale_tok_active;   /* owned by the TinyCC-side file */
extern _Thread_local int whale_gen_ok;       /* set by whale_gen_cb, read by the interface */
extern _Thread_local int whale_gen_pure;     /* 0 once a global read is emitted (no memoising) */
extern _Thread_local int whale_gen_objs;     /* object slots the emitted function uses (0 = none) */
int JS_WhaleCompileTokens(struct TCCState *s, void (*emit)(void *), void *emit_ctx);

/* WhaleJS services implemented in quickjs.c. The generated code only *names*
   the runtime helpers (they are emitted as tokens), but tcc_add_symbol() below
   takes their real addresses, so these need declarations. */
int JS_WhaleToInt32(double d);
int JS_WhaleGetGlobalNum(JSContext *ctx, int atom, double *out);

/* Opcode ids and sizes, taken from the same quickjs-opcode.h the interpreter
   uses. The enum mirrors OPCodeEnum in quickjs.c: the DEF entries first, then
   the short (def) entries that alias the temporary opcode range. */
typedef enum OPCodeEnum {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f) OP_ ## id,
#define def(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef def
#undef DEF
#undef FMT
    OP_COUNT,
    OP_TEMP_START = OP_nop + 1,
    OP___dummy = OP_TEMP_START - 1,
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f)
#define def(id, size, n_pop, n_push, f) OP_ ## id,
#include "quickjs-opcode.h"
#undef def
#undef DEF
#undef FMT
    OP_TEMP_END,
} OPCodeEnum;

/* Sizes come from the engine (short_opcode_info) so they can never drift from
   the interpreter's own table. */
static int whale_op_size_of(int op)
{
    return JS_WhaleOpSize(op);
}

static uint32_t whale_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t whale_get_u16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}
/* =========================================================================
 * WhaleJS: JIT code generation (TinyCC backend)
 *
 * Shape compiled: functions that are numeric end to end, plus self-recursive
 * ones. An abstract interpreter walks the bytecode with the type lattice
 * {UNKNOWN, NUM, BOOL, SELF}; when every value reaching an arithmetic op, a
 * local read, a call argument or the return is NUM/BOOL, the whole function runs
 * in the C double domain (locals and stack slots become double C locals), so the
 * inner loop is a few machine instructions instead of a JSValue dance.
 *
 * Why double for everything numeric: a JS Number IS a double, so arithmetic in
 * the double domain is already spec behaviour, int32 overflow included. No range
 * checks and no deopt are needed for overflow - only for non-numbers.
 *
 * Recursion: `call` is only accepted when the callee is *this* function
 * (get_var_ref checked against the running function at run time). That keeps the
 * compiled function side-effect free, which is what makes deoptimization safe to
 * re-run: a mismatched type sets *deopt, JS_CallInternal drops the compiled entry
 * and simply interprets the same frame again.
 *
 * Optimisation notes (see also temp/tcc_to_optimize.md): TCC has no register
 * allocator worth the name and spills at every statement boundary, so the emitter
 * works hard to keep the variable count and the stack-slot round trips low:
 *   - <load> <load> <binop> [put_loc] folds into one assignment
 *   - <load> put_loc folds into a direct copy
 *   - arguments are unboxed once into A0..An
 * That is also why constants fold for free: they never become variables.
 * ========================================================================= */

#include "libtcc.h"

/* implemented inside the TinyCC translation unit (src/tcc/whale_tcc_iface.c) */
int JS_WhaleTccProbe(void);
void JS_WhaleTokPush(int t, double val);
extern _Thread_local int whale_tok_active;   /* owned by the TinyCC-side file */
int JS_WhaleCompileTokens(struct TCCState *s, void (*emit)(void *), void *emit_ctx);
/* skip the CRT libraries for this state (iface); the JIT registers every
   external it needs as a host symbol instead */
void JS_WhaleTccNoStdLibs(struct TCCState *s);

/* libgcc-style 64-bit helpers, compiled into this library from
   src/tcc/lib/libtcc1.c and registered as host symbols so generated code that
   does 64-bit division / float conversion links with no libtcc1-64.a. */
long long __divdi3(long long, long long);
long long __moddi3(long long, long long);
unsigned long long __udivdi3(unsigned long long, unsigned long long);
unsigned long long __umoddi3(unsigned long long, unsigned long long);
long long __ashldi3(long long, int);
long long __ashrdi3(long long, int);
unsigned long long __lshrdi3(unsigned long long, int);
double __floatundidf(unsigned long long);
unsigned long long __fixunsdfdi(double);
long long __fixdfdi(double);
float __floatundisf(unsigned long long);
unsigned long long __fixunssfdi(float);
long long __fixsfdi(float);

/* No TCC runtime directory is searched for, and there is no API to point the
   JIT at one: the JIT links nothing from disk. Every external the generated
   code references is registered as a host symbol and the CRT libraries are
   skipped (JS_WhaleTccNoStdLibs), so libtcc1-*.a and the PE .def files are
   never opened - not from a package, not from a temp dir, not from
   thirdparty/tcc-runtime. */

/* type lattice for the specialization pass. WHALE_JIT_MAX_SLOTS is in
   whale_jit.h (the engine reads it too). */
enum {
    WHALE_T_UNKNOWN = 0,
    WHALE_T_NUM = 1,  /* Number: held as double while specialized */
    WHALE_T_BOOL = 2, /* true / false, usable as 1 / 0 */
    WHALE_T_SELF = 3, /* this function, usable only as a call target */
    WHALE_T_OBJ = 4,  /* a JS object (typed array). Only the typed-array helpers
                         may touch it; anything else deopts. */
    WHALE_T_I32 = 5,  /* a number already known to be an in-range int32, so ToInt32
                         on it is just a cast. Bitwise results always are. */
    WHALE_T_ARR = 6,  /* a packed array. Its elements are JSValue, so only the
                         structural parts go through the engine. */
    WHALE_T_ICONST = 7, /* a literal int32. ToInt32 of it is a cast to a known
                           constant, so the whole range test is unnecessary -
                           bitwise code is full of these (255, 3, 1, 0xffff). */
    WHALE_T_FN = 9,   /* a function this compilation can see through: the local
                         it sits in and the pool entry it came from are both
                         compile-time facts, so a call to it can be expanded. */
    WHALE_T_VAL = 8,  /* an arbitrary JSValue parked in an object slot: a global
                         function (a call target) or a property that is not a
                         number. Only a call may consume it - arithmetic on it
                         deopts, and that is what keeps it safe. */
    WHALE_T_STRUCT = 10, /* an object slot whose observed shape set is settled, held
                            as a C struct instead of a JSValue: no shape check, no
                            tag branch, no heap chase, one load per field. A field
                            that is not in every observed shape keeps its slot and
                            gets a presence flag - reserving eight bytes is cheap
                            next to the access it replaces. */
    WHALE_T_VRFN = 11, /* a closure slot read as a call target, resolved at
                          compile time to the function it held then. The call is
                          expanded inline behind an identity guard: if the slot
                          no longer holds that function, the guard deopts. The
                          byte carries the var_ref index, not a slot number. */
    WHALE_T_IBIT = 12, /* a bare int expression (no `(double)` wrapper): produced
                          by a bitwise op whose operands were all int-clean, or
                          by an int-region mirror read. Consuming it is zero
                          conversion (it already is an int); anything needing a
                          double (arithmetic, compare promotion aside) wraps it.
                          Merges down to NUM like I32 - it is a hint, not a value. */
};

/* The object slot a type carries, packed into the same byte as the type.

   cur[] is snapshotted at every jump target, so an object's slot number has to
   travel with its type rather than in a parallel array that would need its own
   snapshot handling. The low nibble holds the type, the rest the slot + 1 - so
   every decoder stays a shift and a mask, and an object's word never equals
   WHALE_T_NUM/BOOL/SELF, so every existing type check rejects it automatically.

   The word used to be one byte, which left 4 bits for the slot and capped the
   encodable slots at 15. That cap is what refused `_loop` in jit-big-frame: it
   needed 16 slots. The runtime frame's slot count has nothing to do with this
   encoding - only the *type word* was small. */
typedef uint16_t whale_ty_t;
#define WHALE_OBJ_T(slot)  ((whale_ty_t)(WHALE_T_OBJ | (((slot) + 1) << 4)))
#define WHALE_IS_OBJ(t)    (((t) & 0x0f) == WHALE_T_OBJ)
#define WHALE_OBJ_SLOT(t)  ((int)((t) >> 4) - 1)
/* a packed array carries its slot the same way an object does */
#define WHALE_ARR_T(slot)  ((whale_ty_t)(WHALE_T_ARR | (((slot) + 1) << 4)))
#define WHALE_IS_ARR(t)    (((t) & 0x0f) == WHALE_T_ARR)
/* an arbitrary JSValue parked in a slot, named the same way as an object's */
#define WHALE_VAL_T(slot)  ((whale_ty_t)(WHALE_T_VAL | (((slot) + 1) << 4)))
#define WHALE_IS_VAL(t)    (((t) & 0x0f) == WHALE_T_VAL)
#define WHALE_VAL_SLOT(t)  ((int)((t) >> 4) - 1)
/* an unboxed struct: the same slot numbering, a different thing living in it */
#define WHALE_STRUCT_T(slot) ((whale_ty_t)(WHALE_T_STRUCT | (((slot) + 1) << 4)))
#define WHALE_IS_STRUCT(t)   (((t) & 0x0f) == WHALE_T_STRUCT)
#define WHALE_STRUCT_SLOT(t) ((int)((t) >> 4) - 1)
/* a closure slot resolved to a function at compile time: the byte carries the
   var_ref index (0..3), not a slot number. Only that small range: the high
   nibble has four bits, so indices 0..14 fit and 15 would alias the type's own
   low nibble. The VRFN path is guarded by WHALE_VRFN_MAX rather than
   WHALE_VR_MAX for exactly this reason - the wider tables above serve the
   `_p<n>` cells, which are named by an index that does not have to fit in a
   type byte. */
#define WHALE_VRFN_MAX 15
#define WHALE_VRFN_T(idx)  ((whale_ty_t)(WHALE_T_VRFN | (((idx) + 1) << 4)))
#define WHALE_IS_VRFN(t)   (((t) & 0x0f) == WHALE_T_VRFN)
#define WHALE_VRFN_IDX(t)  ((int)((t) >> 4) - 1)

/* Anything that carries an object slot - a plain object, a packed array, or an
   arbitrary value - encodes the slot the same way, so one accessor serves all
   three. WHALE_T_VAL only exists because a value from a call is not a literal
   whose shape we can see; the slot mechanics are identical.

   WHALE_T_STRUCT is deliberately NOT in here. It carries a slot number like the
   others, but what sits in that slot is a C struct and not a JSValue, so every
   existing site that would treat it as a parked value has to refuse it instead.
   Leaving it out of this test is what makes that happen without touching them. */
#define WHALE_IS_SLOT(t)   (WHALE_IS_OBJ(t) || WHALE_IS_ARR(t) || WHALE_IS_VAL(t))
#define WHALE_SLOT(t)      ((int)((t) >> 4) - 1)

/* Every type that carries an object slot in its high nibble, structs included.

   WHALE_IS_SLOT above leaves structs out on purpose: a frame-column struct keeps
   its values in the columns, so a site that would treat the slot as a parked
   JSValue must refuse it. But the question "which slot is this object in" has the
   same answer for all four, and so does "may this leave the function" and "can two
   edges meet here". Asking those with the three-of-four predicate is how a run of
   separate bugs happened, each one a site that had forgotten about structs:

     - `return` enumerated ARR/OBJ/VAL by hand instead of using a predicate, so a
       function returning a laid-out object was refused outright;
     - put_field and get_field tested `!WHALE_IS_SLOT(ta)` before their struct arm,
       so every read and write on an unboxed object went to the engine instead;
     - put_loc and set_loc each handled a struct without registering its object slot
       in loc_slot[], so the entry edge and the back edge of a loop disagreed about
       which slot held the variable.

   Use this predicate for those questions. Use WHALE_IS_SLOT where the point is
   "this is a JSValue in a slot" - that is what it is for. */
#define WHALE_IS_OBJLIKE(t)  (WHALE_IS_SLOT(t) || WHALE_IS_STRUCT(t))

/* ------------------------------------------------------------------------
 * Token emitters.
 *
 * The generator pushes tokens straight into TinyCC's parser - there is no text
 * stage and therefore no lexer, no keyword table and no literal scanner. The
 * keywords are compile-time constants here (TOK_DOUBLE, TOK_RETURN, ...), so
 * nothing can be mistaken for an identifier or collide with a TinyCC keyword.
 * ---------------------------------------------------------------------- */
/* wk = keyword (JS_WK_*), wt = punctuation / single-char operator */
static void wsrc(const char *s);   /* the generated-source mirror, defined below */
static void whale_comma_close(void);   /* comma-fused stores, defined below */
static int whale_comma_open;   /* comma sequence state, defined below */
static int *whale_comma_out;   /* output buffer the open statement lives in */
static int whale_comma_base;   /* output length the open statement started at */
static int whale_comma_len;    /* token length of the open statement so far */

static void wk(int w)
{
    /* Mirror the keyword as well. JS_WhaleTokKw pushes a TinyCC token straight
       through, so the WHALE_JIT_SRC dump used to be missing every keyword - a
       `return` read as an absent `return`, and `if (...) { ... }` read as a bare
       block. Both sent this session's debugging after things that were not there.
       The order matches JS_WhaleTokKw's table. */
    static const char *const kwname[] = {
        "int", "char", "void", "long", "unsigned", "float",
        "double", "static", "extern", "typedef", "struct", "return",
        "if", "else", "while", "for", "do", "break", "continue",
        "goto", "switch", "case", "default", "sizeof", "register",
        "union", "enum", "short",
    };

    /* `if` and `goto` always start a statement in our output (no expression-
       level ifs): an open comma sequence ends here. This covers every branch
       emission (compare-into-branch, head test, back edge) without touching
       each site - and expression keywords (types, return is handled at its
       own site) never trip it. */
    if (w == JS_WK_IF || w == JS_WK_GOTO)
        whale_comma_close();
    if (w >= 0 && w < (int)(sizeof(kwname) / sizeof(kwname[0]))) {
        wsrc(kwname[w]);
        wsrc(" ");
    }
    JS_WhaleTokKw(w);
}

/* WhaleJS: with WHALE_JIT_SRC=<file> the generated C source is mirrored into that
   file as it is emitted. The disassembled code section can only be counted, not
   read - it is dumped before relocation, so objdump cannot name a single callee.
   The token wrappers below, on the other hand, are handed the literal text, so
   mirroring them reconstructs the source and makes it possible to see which helpers
   sit inside a loop body. */
static FILE *whale_src_fp;
static int whale_src_tried;

static void wsrc(const char *s)
{
    /* The generated-source mirror lives in whale_next_token() now, where the token
       stream is consumed in its final order. Mirroring here recorded an expression
       while it was still pending in the fold sink, so the text was out of order and
       folded expressions were absent. This stays as the one call site it was, kept
       so the emit helpers do not all have to change. */
    (void)s;
}

static void wt(int t)
{
    if (whale_src_fp || !whale_src_tried) {
        char b[3];

        b[0] = (char)t; b[1] = (t == ';' || t == '{' || t == '}') ? '\n' : ' '; b[2] = 0;
        wsrc(b);
    }
    JS_WhaleTokChar(t);          /* punctuation / single-character operators */
}

static void wt_id(const char *name)
{
    if (whale_src_fp || !whale_src_tried) {
        char b[256];

        snprintf(b, sizeof b, "%s ", name);
        wsrc(b);
    }
    JS_WhaleTokIdent2(name);
}

static void wt_slot(const char *prefix, int n)
{
    if (whale_src_fp || !whale_src_tried) {
        char b[64];

        snprintf(b, sizeof b, "%s%d ", prefix, n);
        wsrc(b);
    }
    JS_WhaleTokSlot(prefix, n);  /* L0 / v3 / A2 */
}

static void wt_int(int v);

/* A slot of the generated function's scratch state. Value temporaries live
   in a bare `_wsv[]` array (never zero-initialised: every slot is assigned
   before it is read, so initialising it is pure per-call tax - fib paid ~3KB
   of it 240M times). Everything else (field caches, call slots, TAU8
   caches, presence flags) lives in the zero-initialised `_wsc` block, whose
   zero state is load-bearing (fv[] == 0 means "uncached", fver starts at 1
   to differ from it). */
static void wt_arr(const char *field, int n)
{
    if (field[0] == 'v' && field[1] == '\0') {
        wt_id("_wsv"); wt('['); wt_int(n); wt(']');
        return;
    }
    wt_id("_wsc"); wt('.'); wt_id(field); wt('['); wt_int(n); wt(']');
}

/* ELS: the hottest materialised slots skip the state block and live in
   pinned `register double` locals (`_wv0..7`, declared in the prologue).
   whale_vname values >= WHALE_VPIN_BASE are pin slots (index minus base),
   smaller ones are _ws.v[] indices as before. Only fold_materialize() hands
   out pin slots (never address-taken: field helpers take &v[nm] of their own
   fresh names, never of a fold slot), and only inside loops (a materialised
   value there is recomputed per trip and re-read, so the register pays). */
/* The fresh-name space: every `v[]` index fold_materialize hands out. Its size
   is a property of the program (one name per materialisation), not of the
   engine, so it has to cover a large function - 4096 names is 32KB of `_wsv`
   tail and covers anything realistic. Past it the generator refuses rather
   than emitting a name the prologue never declared. */
#define WHALE_VSER_MAX 4096
/* Pin slots sit above the fresh-name space, so the two can never collide. */
#define WHALE_VPIN_BASE (WHALE_VSER_MAX + 1)
#define WHALE_VPIN_MAX 8
/* Canonical slot names: one `v` index per operand-stack slot, used only where
   two control-flow edges have to agree on where a live value lives (a branch
   edge and its join). They live above the pin slots, and wt_vname maps them
   back into the spare tail of _wsv. */
#define WHALE_CANON_BASE (WHALE_VPIN_BASE + WHALE_VPIN_MAX)
/* How many canonical per-slot names the tail reserves. It is the operand-stack
   depth, not the local count: a canonical name exists per live stack slot. */
#define WHALE_CANON_MAX 32
/* Extra generator-side operand slots above the caller's stack_size, for the
   inlined callee's own pushes (see state_len in whale_jit_gen). */
#define WHALE_INLINE_EXTRA 8
/* A variable name that means "the `_r` local of the self-call block". A
   self-recursive call's result is already a C local in the block it was
   computed in, so copying it into the value pool only adds a store and a
   load per level. This name makes later uses read `_r` directly. */
static int whale_vpin_next;   /* pin slots handed out, reset per compile */
/* Where the canonical per-slot names land in `v[]`: right after the fresh-name
   region the prologue actually declared for this function. Set once per
   compilation (see the prologue), because the fresh region is now sized from
   the function's bytecode length rather than a constant. */
static int whale_canon_base;
static void wt_vname(int nm)
{
    if (nm >= WHALE_CANON_BASE)
        wt_arr("v", whale_canon_base + (nm - WHALE_CANON_BASE));
    else if (nm >= WHALE_VPIN_BASE)
        wt_slot("_wv", nm - WHALE_VPIN_BASE);
    else
        wt_arr("v", nm);
}

static void wt_op(int o)
{
    /* Mirror the operator as well. wt() mirrors single characters, but every
       multi-character operator comes through here and goes straight to TinyCC, so
       the generated-source dump used to show `a b` where the code was `a + b`.
       That is what made a correct `st.a = st.a + st.e` read as an assignment of
       nothing, and sent this session after a bug that was not there. The order
       matches JS_WhaleTokOp's table. */
    static const char *const opname[] = {
        "+", "-", "*", "/", "<", "<=", ">", ">=", "==", "!=", "||", "&&",
        "<<", ">>", ">>>", "->", ".",
    };

    if (o >= 0 && o < (int)(sizeof(opname) / sizeof(opname[0]))) {
        wsrc(opname[o]);
        wsrc(" ");
    }
    JS_WhaleTokOp(o);
}

static void wt_int(int v)
{
    if (whale_src_fp || !whale_src_tried) {
        char b[32];

        snprintf(b, sizeof b, "%d ", v);
        wsrc(b);
    }
    JS_WhaleTokInt(v);
}

static void wt_num(double v)
{
    if (whale_src_fp || !whale_src_tried) {
        char b[64];

        snprintf(b, sizeof b, "(double)%.17g ", v);
        wsrc(b);
    }
    JS_WhaleTokDouble(v);
}

/* ---- helpers the generated code calls back into ---- */

/* Is closure slot idx of the frame that is currently running equal to `self`?
   Only true for a direct self-recursive reference, which is the single call
   shape we compile. Borrowed reference: no dup/free needed. */

/* Self-recursive call: go back through the engine so the callee gets a proper
   frame. The callee is this same function object, so it re-enters this JIT
   entry rather than the interpreter. */

/* The process-wide TCCState plus the per-compile function names. The state is
   created on the first compile and lives until process exit; every later compile
   is another file inside it, so the generated names carry a counter to stay
   unique while earlier functions' code remains live. */
static TCCState *whale_jit_state;
static unsigned whale_jit_seq;
/* WhaleJS: dump the finished code section so it can be disassembled. Defined in
   tccgen.c, which is the only place text_section is in scope. */
void JS_WhaleDumpCode(FILE *f);
/* ELS pin map scope: one JIT compilation (core + wrapper share it). Defined in
   tccgen.c next to the mechanism. */
void JS_WhalePinEnter(void);
void JS_WhalePinLeave(void);

static char whale_core_name[40];
static char whale_entry_name[40];
/* The numeric-leaf entry's name, filled when one is emitted (see whale_gen_nat). */
static char whale_nat_name[40];

/* The x86-64 direct emitter (whale_wwx64.c). It produces the numeric core as
   machine code, straight from the bytecode - no C tokens, no TinyCC. The
   wrapper still comes from the generator, so the two halves have to agree on
   how the core is reached: `whale_wwx64_call(id, ...)` is a host function the
   wrapper calls, and it dispatches to the emitted core. A tcc_add_symbol'd
   pointer cannot be used for that - TCC re-bases added symbols it considers
   section-bound on the next relocate, which corrupts the pointer.

   When the emitter declines (a shape outside the numeric subset), the whole
   function goes through TinyCC as before. Correctness never depends on it. */
#ifdef TCC_TARGET_X86_64
int whale_wwx64_try(const JSWhaleFuncInfo *info, void **core_out);
int whale_wwx64_last_id(void);
int whale_wwx64_enabled(void);
double whale_wwx64_call(int id, void *ctx, JSValue *args, double *An,
                        int *deopt, JSValue *ret_obj, void *var_refs);
#endif
/* Set when the current compile produced its core through whale_wwx64: the
   wrapper then calls the dispatcher instead of naming whale_jit_core_<n>. */
static int whale_core_is_native;
static int whale_core_native_id;
/* The emitted core, kept only until the token stream is finished: the wrapper
   text needs nothing from it. */
static void *whale_core_native;
/* Output position where the core's text starts, so it can be dropped as one
   unit when the direct emitter produced the core instead (see the truncation
   at the end of the core). */
static int core_out_save;
/* Set by the generator when the function it just lowered has the numeric-leaf
   shape: every argument a number, every return a number, no object work, no
   calls, no closure state. Such a function can be entered without a JSValue
   frame and without boxing, which is what a front-end helper needs. */
int whale_gen_nat = 0;


/* quickjs.h declares these as static inline, so they have no external linkage
   and nothing outside this translation unit can resolve them - which a shared
   object loaded at run time must. Generated code calls them, so they get
   wrappers that do have linkage, and the emitted prototype names the wrapper.
   Registering the wrapper in whale_host_syms is what keeps TinyCC resolving the
   same name, because both backends read that one table. */
JSValue JS_WhaleNewFloat64(JSContext *ctx, double d)
{
    return JS_NewFloat64(ctx, d);
}

JSValue JS_WhaleNewBool(JSContext *ctx, int b)
{
    return JS_NewBool(ctx, b);
}
/* JS_UNDEFINED is a macro, so generated code cannot name it. A function whose
   every exit is `return;` (the empty body, `return;`, and every noop callback
   a front end hands to a library) has to hand back exactly that value. */
JSValue JS_WhaleUndefined(JSContext *ctx)
{
    (void)ctx;
    return JS_UNDEFINED;
}
JSValue whale_jit_box_num(JSContext *ctx, double d)
{
    if (d >= -2147483648.0 && d <= 2147483647.0) {
        int i = (int)d;

        if ((double)i == d)
            return JS_MKVAL(JS_TAG_INT, i);
    }
    return JS_NewFloat64(ctx, d);
}

/* returns 1 and stores the value when v is a number */
int whale_jit_unbox_num(JSContext *ctx, JSValue v, double *out)
{
    int t = JS_VALUE_GET_TAG(v);

    if (t == JS_TAG_INT) {
        *out = (double)JS_VALUE_GET_INT(v);
        return 1;
    }
    if (JS_TAG_IS_FLOAT64(t)) {
        *out = (double)JS_VALUE_GET_FLOAT64(v);
        return 1;
    }
    return 0;
}

/* Is this opcode a direct call? Used to tell a closure slot that is a
   self-recursive call target from one that is an enclosing function's
   captured variable. A switch rather than a range test, because opcodes
   generated by these macros are not guaranteed to be adjacent. */
static int whale_is_call_op(int op)
{
    switch (op) {
    case OP_call: case OP_call0: case OP_call1: case OP_call2: case OP_call3:
    /* A tail call takes its callee from the stack exactly the way a plain call
       does - the only difference is that the result is the function's result.
       Leaving it out here is not a missed optimisation: every caller of this
       predicate asks "is the value a function", and the answer decides whether a
       closure slot is parked as a value or read as a number. A captured helper
       called in tail position was therefore read as a number and the whole
       function refused at the call (`return opaque(g)`). */
    case OP_tail_call:
    /* `new F(...)` takes its callee the same way a call does: the slot read just
       before it is a function, not a number. Leaving this out typed `Error` as a
       number, and `throw new Error(m)` then refused the whole function. */
    case OP_call_constructor:
        return 1;
    default:
        return 0;
    }
}

/* Does the closure slot read at `pos` feed a call? The arguments in between
   mean the call is not the very next opcode - `fib(n-1)` reads the slot, then
   pushes the argument and subtracts, and only then calls - so a one-opcode
   lookahead misses it and the function stopped compiling entirely. Looking a
   few instructions ahead is enough, and being wrong here only means falling
   back to the self-recursion reading of the slot, which then bails out rather
   than computing something wrong. */
/* How a closure slot that feeds a call is read - see the note where it is
   defined (whale_tcc_iface.c). The engine compiles both readings when a
   function needs it, so this is set by the caller rather than sniffed here. */
extern _Thread_local int whale_assume_self;
/* 1 when this compilation put a "is this closure slot this function?" check in
   the entry, i.e. when the two readings above actually differ for this
   function. That is what tells the engine a second compilation is worth it. */
_Thread_local int whale_gen_self_ref = 0;

/* Does this instruction push a literal or a variable read? Used only to look a
   few instructions ahead for the `f(a, b)` shape. */
static int whale_is_push_op(int op)
{
    switch (op) {
    case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
    case OP_push_i8: case OP_push_i32:
    case OP_push_const: case OP_push_const8:
    case OP_get_loc0: case OP_get_loc1: case OP_get_loc2: case OP_get_loc3:
    case OP_get_loc:
    case OP_get_arg0: case OP_get_arg1: case OP_get_arg2: case OP_get_arg3:
    case OP_get_arg:
        return 1;
    default:
        return 0;
    }
}

/* Does this instruction add exactly one value to the operand stack, and take
   nothing away? Used to walk from a function read to the call that consumes it:
   the call is what makes WHALE_T_FN legal, and it can be several instructions
   away (`inner(k, 1)` is get_loc1; get_loc2; push_1; call2).

   The test is the net stack effect from the interpreter's own arity table, not
   a hand-kept list: an op that pops as much as it pushes would leave the
   function itself as one of its operands (`get_loc1; add; call0`), and an op
   that pops more would consume it outright. Either way the value the call site
   reads out of whale_slot_fn[] would no longer be the one this read recorded.
   Counting only net +1 ops cannot do that, and arithmetic counts correctly:
   `inner(a + b, 1)` pushes two values across three ops.

   dup is net +1 but is excluded: it duplicates the top of the stack, which may
   be the function itself, so the count it inflates is not a count of arguments.
   Anything else unlisted stops the walk, and a stopped walk refuses the
   function - the conservative direction. */
static int whale_fn_arg_push(int op)
{
    int n_pop = 0, n_push = 0;

    switch (op) {
    case OP_dup: case OP_insert2: case OP_insert3: case OP_insert4:
    case OP_perm3: case OP_perm4: case OP_perm5:
    case OP_rot3l: case OP_rot3r: case OP_rot4l: case OP_rot5l:
        return 0;   /* rearranges or duplicates: the count would not be arguments */
    default:
        break;
    }
    JS_WhaleOpArity(op, &n_pop, &n_push);
    return (n_pop == 0 && n_push == 1);
}

/* A single local read. The caller has checked the instruction length. */
static int whale_read_local(const uint8_t *pc, int pos)
{
    int op = pc[pos];

    if (op >= OP_get_loc0 && op <= OP_get_loc3)
        return op - OP_get_loc0;
    if (op == OP_get_loc8)
        return (int)pc[pos + 1];
    if (op == OP_get_loc || op == OP_get_loc_check)
        return (int)whale_get_u16(pc + pos + 1);
    return -1;
}

/* A declaration can be elided only when every read is a call target.
   Any other use needs the actual closure as a JSValue. */
static int whale_loc_fn_call_only(const uint8_t *pc, int len, int local)
{
    int pos;

    for (pos = 0; pos < len; ) {
        int op = (int)pc[pos];
        int sz = whale_op_size_of(op);

        if (sz <= 0 || pos + sz > len)
            return 0;
        if (op == OP_get_loc0_loc1) {
            /* pushes two values: which of them a call consumes is not a
               question this walk can answer */
            if (local == 0 || local == 1)
                return 0;
        } else if (op == OP_add_loc || op == OP_inc_loc || op == OP_dec_loc) {
            if ((int)pc[pos + 1] == local)
                return 0;   /* read as a number, never as a callee */
        }
        if (whale_read_local(pc, pos) == local) {
            int nargs = 0, qpos = pos + sz, ok = 0;

            while (qpos < len) {
                int qop = (int)pc[qpos];
                int qsz = whale_op_size_of(qop);

                if (qsz <= 0)
                    break;
                if (qop >= OP_call0 && qop <= OP_call3) {
                    ok = (qop - OP_call0 == nargs);
                    break;
                }
                if (qop == OP_call) {
                    ok = ((int)whale_get_u16(pc + qpos + 1) == nargs);
                    break;
                }
                if (!whale_fn_arg_push(qop))
                    break;
                nargs++;
                qpos += qsz;
            }
            if (!ok)
                return 0;
        }
        pos += sz;
    }
    return 1;
}

/* Pure-numeric opcodes: the generator lowers them to C operators and plain
   variable traffic without calling any helper. Anything else (calls, field /
   array / global access, conversions that need ToInt32/fmod, throws, catches)
   may emit a helper call inside a loop body - and a pinned local spanning such
   a call pays spill+reload per call for zero net gain. The ELS local-pin
   decision consults this per loop body; unlisted opcodes conservatively count
   as "has a call" (safe direction: less pinning, never wrong code). */
/* Does this opcode *consume* a value as a number - an arithmetic, comparison,
   bitwise or coercion operation that pops its operand?

   This is a different question from whale_is_pure_num_op, which answers "is this
   opcode numeric" for a whole family of purposes and therefore also lists
   pushes, stores and control flow. Using that list to decide "does the value
   this instruction pushes feed arithmetic" made every parameter read followed by
   another push look numeric: `fn(i)` is `get_arg0 fn; get_loc1 i; call1`, and
   `get_loc1` is on that list, so the callee was classified as a double and the
   whole function was refused at the call. A push does not consume anything. */
static int whale_is_num_consumer(int op)
{
    switch (op) {
    case OP_add: case OP_sub: case OP_mul: case OP_div: case OP_mod:
    case OP_lt: case OP_lte: case OP_gt: case OP_gte:
    case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
    case OP_neg: case OP_plus: case OP_not: case OP_lnot:
    case OP_and: case OP_or: case OP_xor:
    case OP_shl: case OP_shr: case OP_sar:
    case OP_inc: case OP_dec: case OP_post_inc: case OP_post_dec:
    case OP_is_undefined_or_null:
    case OP_to_propkey: case OP_to_propkey2:
        return 1;
    default:
        return 0;
    }
}

static int whale_is_pure_num_op(int op)
{
    switch (op) {
    case OP_push_minus1:
    case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
    case OP_push_4: case OP_push_5: case OP_push_6: case OP_push_7:
    case OP_push_i8: case OP_push_i16: case OP_push_i32:
    case OP_push_const: case OP_push_const8:
    case OP_push_true: case OP_push_false:
    case OP_get_loc0: case OP_get_loc1: case OP_get_loc2: case OP_get_loc3:
    case OP_get_loc8: case OP_get_loc:
    case OP_get_loc_check:
    case OP_get_loc0_loc1:
    case OP_get_arg0: case OP_get_arg1: case OP_get_arg2: case OP_get_arg3:
    case OP_get_arg:
    case OP_put_loc0: case OP_put_loc1: case OP_put_loc2: case OP_put_loc3:
    case OP_put_loc8: case OP_put_loc:
    case OP_put_loc_check: case OP_put_loc_check_init:
    case OP_set_loc0: case OP_set_loc1: case OP_set_loc2: case OP_set_loc3:
    case OP_set_loc8: case OP_set_loc:
    case OP_add: case OP_sub: case OP_mul: case OP_div: case OP_mod:
    case OP_lt: case OP_lte: case OP_gt: case OP_gte:
    case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
    case OP_neg: case OP_plus: case OP_not: case OP_lnot:
    case OP_and: case OP_or: case OP_xor:
    case OP_shl: case OP_shr: case OP_sar:
    case OP_inc: case OP_dec: case OP_inc_loc: case OP_dec_loc: case OP_add_loc:
    case OP_post_inc: case OP_post_dec:
    case OP_is_undefined_or_null:
    case OP_to_propkey: case OP_to_propkey2:
    case OP_goto: case OP_goto8: case OP_goto16:
    case OP_if_false: case OP_if_false8: case OP_if_true: case OP_if_true8:
    case OP_drop: case OP_dup: case OP_nip: case OP_nip1:
    case OP_return: case OP_return_undef:
        return 1;
    default:
        return 0;
    }
}

/* The local a store writes, or -1. */
static int whale_store_local(const uint8_t *pc, int len, int pos, int sz)
{
    int op = (int)pc[pos];

    (void)len; (void)sz;
    if (op >= OP_put_loc0 && op <= OP_put_loc3)
        return op - OP_put_loc0;
    if (op == OP_put_loc8)
        return (int)pc[pos + 1];
    if (op == OP_put_loc)
        return (int)whale_get_u16(pc + pos + 1);
    return -1;
}

/* The local an instruction writes, or -1. put/set/add/inc/dec and the
   check/uninitialized stores all write; reads and closure-cell writes do
   not. Opcodes the generator does not handle need no entry: they bail the
   whole function, so the written-set is never consulted for them. */
static int whale_writes_local(int op, const uint8_t *pc, int pos)
{
    if (op >= OP_put_loc0 && op <= OP_put_loc3)
        return op - OP_put_loc0;
    if (op >= OP_set_loc0 && op <= OP_set_loc3)
        return op - OP_set_loc0;
    if (op == OP_put_loc8 || op == OP_set_loc8 ||
        op == OP_inc_loc || op == OP_dec_loc || op == OP_add_loc)
        return (int)pc[pos + 1];
    if (op == OP_put_loc || op == OP_set_loc ||
        op == OP_put_loc_check || op == OP_put_loc_check_init ||
        op == OP_set_loc_uninitialized)
        return (int)whale_get_u16(pc + pos + 1);
    return -1;
}

/* Is this argument stored into an object field as its VALUE - `get_arg1;
   define_field x` in `function createElement(type, props) { return { type:
   type, props: props }; }`? Such a parameter is frequently an object (a nested
   props record, a string, null) and can never be unboxed as a number. Missing
   this classified `props` as a double, so every call deopted at the entry guard
   with flag=1 and the factory never ran compiled code - which is exactly the
   vnode shape (`entries=1` on the whole case). */
static int whale_feeds_field_store(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;

    if (k >= len)
        return 0;
    return pc[k] == OP_define_field || pc[k] == OP_put_field;
}
/* Does the instruction the get_field's result reaches consume it as a *value* -
   a string, an object, a boolean - rather than as a number?

   The numeric read path calls JS_WhaleObjValueNum, which deopts on anything
   that is not a number, and a deopt re-runs the whole frame without undoing
   what this run already committed. So for these consumers the result has to
   stay in an object slot (JS_WhaleObjFieldVal) instead.

   The consumer is not always the next instruction: `this.s[this.i]` compiles to
   `get_field s; get_loc1; get_field i; get_array_el`, so `s` is consumed with
   one value pushed above it. The window walk follows the stack instead of
   looking one instruction ahead - looking one ahead read `s` as a number,
   deopted on the string, and the re-run then met an `i` that the earlier
   `this.i++` of the same call had already written back (measured: the second
   and every later `new P().m()` answered 'dev' instead of '.dev').

   Three answers:
     0  a numeric consumer, or nothing this can see - take the numeric arm.
     1  a value consumer - park the result in an object slot.
     2  the value reaches something this cannot classify before it is consumed
        (a jump, a call it is not an operand of). Neither arm is safe: the
        numeric one deopts after commits, the value one may not compile. The
        caller hands the single instruction to the engine instead. */
/* How the opcode at `k` uses the value before it, and the walk ceiling. 1 = as
   a value (park it), 0 = as a number or not at all, 2 = cannot tell. */
static int whale_op_uses_value(int op, int idx)
{
    switch (op) {
    case OP_get_field:      /* read a field of it: a nested record */
    case OP_get_field2:     /* or take it as the receiver of one */
    case OP_get_length:     /* `s.length`: a number, but only the engine can
                               answer it for a string */
    case OP_get_array_el:   /* `s[i]`: the container is opaque, the index is not */
    case OP_get_array_el2:
        return idx == 0;
    case OP_put_field:      /* stored as a field's value, or the object holding it */
        return 1;
    case OP_put_array_el:   /* stored as an element, or the array holding it */
        return idx != 1;    /* ...but the index is a number, not a value */
    case OP_define_field:   /* defined as a literal's value */
    case OP_typeof:         /* answered from the value, not from a double */
    case OP_strict_eq:      /* compare the actual tag and identity, including
                               a captured sentinel in a callback */
    case OP_strict_neq:
    case OP_lnot:           /* `!x` is JS_ToBool - the arm has a parked-value
                               path, so the read that feeds it must stay parked.
                               `!(st = it.n()).done` is that shape: the field is
                               a boolean, tag 1, and the numeric read only
                               accepts int/float64 - it deopted, the re-run met
                               state the first run had already changed. */
    case OP_throw:          /* thrown as it is */
    case OP_for_in_start:   /* `for (k in o.obj)` */
    case OP_for_of_start:   /* `for (v of o.arr)` */
    case OP_return:
    case OP_return_undef:
        return 1;
    default:
        return 0;
    }
}

/* True when the stack does not carry past this opcode: a jump or a call would
   leave the value's type to the merge at the target, which the generator's
   per-instruction type byte cannot express. */
static int whale_ends_block(int op)
{
    switch (op) {
    case OP_goto: case OP_goto8: case OP_goto16:
    case OP_if_false: case OP_if_false8: case OP_if_true: case OP_if_true8:
    case OP_gosub: case OP_ret:
    case OP_return_async: case OP_throw_error:
    case OP_call: case OP_call0: case OP_call1: case OP_call2: case OP_call3:
    case OP_tail_call: case OP_tail_call_method: case OP_call_method:
    case OP_call_constructor: case OP_apply: case OP_apply_eval:
        return 1;
    default:
        return 0;
    }
}

static int whale_consumes_value_at(const uint8_t *pc, int len, int k)
{
    int above = 0;      /* stack slots pushed above the value since the read */
    int local = -1;     /* an intervening put_loc took it off the stack */
    int hops = 0;

    while (k >= 0 && k < len && hops < 8) {
        int op = (int)pc[k], n_pop = 0, n_push = 0, sz;

        sz = whale_op_size_of(op);
        if (sz <= 0 || k + sz > len)
            return 2;
        /* `var row = step.value; visit(row)` stores the value before the
           callee is loaded. Follow the first reload in this basic block,
           keeping the same walk budget. An overwrite ends this live range. */
        if (local >= 0) {
            if (whale_read_local(pc, k) == local) {
                local = -1;
                above = 0;
            } else if (op == OP_get_loc0_loc1 && local <= 1) {
                above = 1 - local;
                local = -1;
            } else if (whale_writes_local(op, pc, k) == local ||
                       whale_ends_block(op) || op == OP_return ||
                       op == OP_return_undef || op == OP_throw || op == OP_catch) {
                return 0;
            }
            k += sz;
            hops++;
            continue;
        }
        /* An unconditional jump does not touch the stack, so the value is
           still there at the target and the walk can follow it. Refusing here
           is what made `c ? o.s : 1` read `o.s` as an opaque value: the ternary
           compiles to `<a>; goto L; <b>; L:`, so the read was followed by a
           goto, the walk gave up, get_field took the value arm, and at the join
           VAL met ICONST and merged to UNKNOWN - the whole function then
           refused at the `add`. `return c ? o.s : 1` failed the same way.

           Only the unconditional forms: a conditional jump has two edges and
           the value's fate differs between them, which is exactly the case
           this function cannot answer. */
        if (op == OP_goto8 || op == OP_goto16 || op == OP_goto) {
            int tgt = -1;

            if (op == OP_goto8 && k + 1 < len)
                tgt = k + 1 + (int8_t)pc[k + 1];
            else if (op == OP_goto16 && k + 2 < len)
                tgt = k + 1 + (int16_t)((uint32_t)pc[k + 1]
                                        | ((uint32_t)pc[k + 2] << 8));
            else if (op == OP_goto && k + 4 < len)
                tgt = k + 1 + (int32_t)((uint32_t)pc[k + 1]
                                        | ((uint32_t)pc[k + 2] << 8)
                                        | ((uint32_t)pc[k + 3] << 16)
                                        | ((uint32_t)pc[k + 4] << 24));
            if (tgt < 0 || tgt >= len || tgt == k)
                return 2;
            k = tgt;
            hops++;
            continue;
        }
        switch (op) {
        case OP_dup: case OP_insert2: case OP_insert3: case OP_insert4:
        case OP_perm3: case OP_perm4: case OP_perm5:
        case OP_rot3l: case OP_rot3r: case OP_rot4l: case OP_rot5l:
            return 2;       /* the value is duplicated or moved: no type */
        default:
            break;
        }
        JS_WhaleOpArityAt(pc, len, k, &n_pop, &n_push);
        if (n_pop < 0 || n_push < 0)
            return 2;
        if (above < n_pop) {
            /* idx counts from the bottom of the operand group: for a call, 0 is
               the callee and 1.. are its arguments. An argument is handed to the
               engine as a JSValue, so a value the walk reaches in that position
               has to be parked - the numeric arm would call
               JS_WhaleObjValueNum on it and deopt after committing whatever this
               run already wrote. `_c(rd.superClass)` is that shape:
               get_var_ref0 _c; get_loc0 rd; get_field superClass; call1.
               The callee is not decided here: it is checked against
               WHALE_T_SELF / WHALE_T_FN at the call itself. */
            int idx = n_pop - 1 - above;

            if (idx >= 1 &&
                (op == OP_call || (op >= OP_call0 && op <= OP_call3) ||
                 op == OP_tail_call || op == OP_call_method ||
                 op == OP_tail_call_method || op == OP_call_constructor))
                return 1;
            local = whale_store_local(pc, len, k, sz);
            if (local < 0)
                return whale_op_uses_value(op, idx);
            k += sz;
            hops++;
            continue;
        }
        if (whale_ends_block(op))
            return 2;       /* it crosses an edge nothing here can follow */
        above += n_push - n_pop;
        k += sz;
        hops++;
    }
    return local >= 0 ? 0 : 2;
}
/* Is operand `idx` of this opcode the *object* it operates on - the receiver of a
   property access, the array of a store? Narrower than whale_op_uses_value,
   which answers "travels as an opaque value" and therefore also says yes for the
   value being stored and for a returned value. A parameter that is the receiver
   of a store has to be parked; one that is only the value being stored, or is
   returned, does not. */
static int whale_op_wants_object(int op, int idx)
{
    switch (op) {
    case OP_get_field: case OP_get_field2: case OP_get_length:
    case OP_get_array_el: case OP_get_array_el2:
    case OP_put_field: case OP_put_array_el:
        return idx == 0;
    default:
        return 0;
    }
}

/* Does the value this instruction leaves on the stack become the *object* of a
   property access or a store? `o.flag = a === b` is `get_arg0 o; get_arg1;
   get_arg2; strict_eq; put_field` - the receiver sits three instructions above
   the store that uses it, so the adjacency test (whale_next_is_field_read,
   whale_feeds_field_store) misses it and `o` is read as a double. The walk
   follows the stack instead: `above` counts what sits on top of our value, and
   when an opcode reaches down to us we ask which of its operands we are. */
static int whale_feeds_object_use(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;
    int above = 0;
    int n = 0;

    while (k < len && n < 20) {
        int o = (int)pc[k];
        int s = whale_op_size_of(o);
        int n_pop = 0, n_push = 0;

        if (s <= 0)
            return 0;
        if (whale_ends_block(o))
            return 0;
        /* For a computed assignment the receiver and key meet the first
           swap, and the RHS meets the second conversion. All three may
           hold arbitrary JSValues. Stopping at the swap would repeatedly
           specialize this write for numbers and fail at insert3. */
        if (o == OP_swap && above <= 1 && k + 2 < len &&
            ((pc[k + 1] == OP_dup && pc[k + 2] == OP_is_undefined_or_null) ||
             (pc[k + 1] == OP_to_propkey && pc[k + 2] == OP_swap &&
              k + 4 < len && pc[k + 3] == OP_insert3 && pc[k + 4] == OP_put_array_el)))
            return 1;
        JS_WhaleOpArityAt(pc, len, k, &n_pop, &n_push);
        if (n_pop < 0 || n_push < 0)
            return 0;
        if (n_pop > above)
            return whale_op_wants_object(o, n_pop - 1 - above);
        above += n_push - n_pop;
        k += s;
        n++;
    }
    return 0;
}

/* Is this argument used in an arithmetic or comparison operation - i.e. does it
   have to be a double? `get_arg1; push_1; add` in `b: v + 1`. A parameter that
   is stored into a field and never used numerically may carry any tag; one that
   is used here must be unboxed, whatever else it is also used for. */
static int whale_feeds_numeric(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;

    if (k >= len)
        return 0;
    {
        int o = (int)pc[k];

        if (whale_is_num_consumer(o))
            return 1;
    }
    /* `push_1; add`: the literal sits between the argument and the operator. */
    if (whale_is_push_op((int)pc[k])) {
        int s = whale_op_size_of((int)pc[k]);

        if (s > 0 && k + s < len) {
            int o = (int)pc[k + s];

            return whale_is_num_consumer(o);
        }
    }
    return 0;
}

/* Does this opcode produce a value the numeric path is sure of - a local, an
   argument, a literal, or arithmetic on those? Used by the parameter-store arm:
   a parameter assigned from anything else (a call result, a field read, an
   object) cannot live in A<idx>, which is a C double, so it is parked instead.

   It asks the *producer*, not the successor: `x = f()` stores whatever f
   returned, and the instruction after the store says nothing about it. */
static int whale_producer_numeric(int op)
{
    if (op >= OP_get_arg0 && op <= OP_get_arg3)
        return 1;
    if (op >= OP_get_loc0 && op <= OP_get_loc3)
        return 1;
    if (op == OP_get_loc8 || op == OP_get_loc)
        return 1;
    if (op == OP_get_arg)
        return 1;
    switch (op) {
    case OP_push_i32: case OP_push_i16: case OP_push_0: case OP_push_1:
    case OP_push_2: case OP_push_3: case OP_push_4: case OP_push_5:
    case OP_push_6: case OP_push_7:
    case OP_push_minus1: case OP_push_i8: case OP_push_const8:
    case OP_add: case OP_sub: case OP_mul: case OP_div: case OP_mod:
    case OP_add_loc: case OP_inc: case OP_dec: case OP_neg: case OP_plus:
    case OP_lnot: case OP_not: case OP_and: case OP_or: case OP_xor:
    case OP_shl: case OP_shr: case OP_sar:
    case OP_post_inc: case OP_post_dec:
    case OP_get_loc0_loc1:
        return 1;
    default:
        return 0;
    }
}

/* Is the value this instruction pushes read as the *object* of a property
   access right after? `o.x` compiles to `get_arg0 o`, `get_field x`, so this is
   adjacency. Used to decide how an argument has to travel: a parameter that is
   the receiver of a property access cannot be a plain double. */
static int whale_next_is_field_read(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;

    if (k >= len)
        return 0;
    return pc[k] == OP_get_field || pc[k] == OP_get_field2;
}

/* Is the value this instruction leaves on the stack about to become the callee
   of a call? `f(x)` compiles to `get_var f`, `get_loc0 x`, `call1`, so the
   callee is not adjacent to the instruction that loads it. A short run of pure
   pushes followed by a call is the shape we look for.

   Being wrong here is safe by construction: the value is then marked
   WHALE_T_VAL, and the only thing that accepts a WHALE_T_VAL is a call - any
   arithmetic on it deopts, so the function is simply not compiled. */
static int whale_feeds_call_as_callee(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;
    int above = 0;      /* stack slots pushed above the value since the read */
    int n = 0;

    while (k < len && n < 16) {
        int o = (int)pc[k];
        int s, n_pop = 0, n_push = 0;

        if (getenv("WHALE_FEEDS_DBG"))
            fprintf(stderr, "[feeds] pos=%d k=%d o=%d dup=%d push=%d call=%d\n",
                    pos, k, o, o == OP_dup, whale_is_push_op(o),
                    whale_is_call_op(o));
        if (whale_is_call_op(o))
            return 1;
        /* `console.log(x)` is get_var console; get_field2 log; <args>;
           call_method - the global is the method's receiver, so it travels to
           the engine the same way a callee does. Not folded into
           whale_is_call_op: the other callers of that predicate ask "is the
           value a function", and a receiver is not. */
        if (o == OP_call_method || o == OP_tail_call_method)
            return 1;
        /* Walk by stack depth, not by an allow-list of opcodes. The old form
           only accepted dup / push_atom_value / get_field2 / a push, so an
           argument expression that computes anything stopped it: `new
           Error("e" + (i & 7))` is `get_var; dup; push_atom_value; get_loc;
           push_7; and; add; call_constructor`, and the `and` ended the walk.
           The callee was then typed as a number and the whole function was
           refused - the try/catch shape in real_try_catch.

           `above` is how many slots sit above the value. An opcode that pops
           more than that reaches down into the value's own slot, which means
           the value is being consumed as an operand rather than called -
           the answer is 0. Anything else leaves the value where it is. */
        JS_WhaleOpArityAt(pc, len, k, &n_pop, &n_push);
        if (n_pop < 0 || n_push < 0)
            return 0;
        /* `dup` reaches down into the value's slot but only duplicates it, so
           the value is still there afterwards - one slot deeper. A constructor
           call is `get_var F; dup; <args>; call_constructor`, the bytecode
           needing F twice (as the function and as new.target), so this is the
           first thing the walk meets. */
        if (o == OP_dup) {
            above += 1;
            k += whale_op_size_of(o);
            n++;
            continue;
        }
        /* `get_field2` is the same shape: n_pop 1, n_push 2 - it pops the
           receiver and pushes it back with the field value above it. So the
           value is still there, one slot deeper. `console.log(x)` is
           `get_var console; get_field2 log; <args>; call_method`, and without
           this the walk refused at the get_field2 and the global was typed as
           a number - every function containing a console.log call. */
        if (o == OP_get_field2 || o == OP_get_array_el2) {
            above += 1;
            k += whale_op_size_of(o);
            n++;
            continue;
        }
        if (n_pop > above)
            return 0;               /* this op consumes the value itself */
        /* A *nested* call is an argument expression, not the call this value
           feeds: `eq(a, b, JSON.stringify(x))` is `get_var eq; get_var
           JSON; ...; call_method; call3`. The inner call sits above the
           value, so it neither consumes it nor moves it - the walk can step
           over it and keep counting. Only a call that reaches down INTO the
           value's own slot (n_pop > above, handled above) is the one this
           function is looking for, and that was already answered by the
           whale_is_call_op test at the top of the loop. */
        if (whale_ends_block(o)) {
            int nxt = k + whale_op_size_of(o);

            /* A call whose result is pushed above the value: skip it and
               carry on. A branch, or a call that consumes the value, ends
               the walk. */
            if (!whale_is_call_op(o) && o != OP_call_method &&
                o != OP_tail_call_method && o != OP_call_constructor)
                return 0;
            if (nxt >= len)
                return 0;
            above += n_push - n_pop;
            k = nxt;
            n++;
            continue;
        }
        above += n_push - n_pop;
        s = whale_op_size_of(o);
        if (s <= 0)
            return 0;
        k += s;
        n++;
    }
    return 0;
}

/* Does the value a `get_field2` just read become the method of a
   `call_method`? `console.log(a, b)` is `get_var console; get_field2 log;
   <a>; <b>; call_method`, so the field value sits under the arguments. Counts
   net +1 pushes from just after the read and requires the call they lead to to
   take exactly that many arguments. Stops at anything else - the answer decides
   whether the field is parked as a value or read as a number, and the numeric
   path is the wrong shape for a method.

   A `dup`/shuffle in the argument run refuses: it would move the method out of
   the position call_method reads it from. */
static int whale_feeds_method_call(const uint8_t *pc, int len, int pos_after)
{
    int above = 0, k = pos_after, n = 0;

    /* `above` is the net stack depth above the method value, so an argument
       that is itself an expression counts as the one value it leaves behind:
       `this.s.slice(start, this.i)` pushes `start` (+1) and then `this.i`
       (get_loc2 +1, get_field 0). Counting only pure pushes stopped at the
       get_field, said "not a method call", and the string receiver then went
       down the numeric read path - JS_WhaleObjFieldPtr on a string answers
       NULL, which is a deopt after the body has already written its fields. */
    while (k < len && n < 12) {
        int o = (int)pc[k];
        int s = whale_op_size_of(o), n_pop = 0, n_push = 0;

        if (s <= 0)
            return 0;
        if (o == OP_call_method || o == OP_tail_call_method)
            return ((int)whale_get_u16(pc + k + 1) == above);
        switch (o) {
        case OP_dup: case OP_insert2: case OP_insert3: case OP_insert4:
        case OP_perm3: case OP_perm4: case OP_perm5:
        case OP_rot3l: case OP_rot3r: case OP_rot4l: case OP_rot5l:
            return 0;   /* rearranges: the method is no longer where call_method reads it */
        case OP_goto: case OP_goto8: case OP_goto16:
        case OP_if_false: case OP_if_false8: case OP_if_true: case OP_if_true8:
        case OP_return: case OP_return_undef: case OP_throw: case OP_throw_error:
        case OP_gosub: case OP_ret: case OP_catch:
            return 0;
        default:
            break;
        }
        JS_WhaleOpArityAt(pc, len, k, &n_pop, &n_push);
        if (n_pop < 0 || n_push < 0)
            return 0;
        if (n_pop > above)
            return 0;   /* the op consumes the method itself */
        above += n_push - n_pop;
        k += s;
        n++;
    }
    return 0;
}

/* Is this value used as an *array* - `.length`, indexed in or out?

   `a.length` is adjacent; `a[i]` is get_arg0 a, get_loc0 i, get_array_el, so
   the container sits under the one pushed index; `out[i] = a` is put_array_el
   under two. The walker counts pure pushes and answers only when an array use
   appears with this value as its container. Being wrong is safe: the argument
   then travels as a plain number and any object use deopts.

   The window has to track the operand stack rather than accept only a run of
   pushes. `pts[k] = makePoint(...)` evaluates the container, then the index,
   and then goes through the assignment-target dance the parser emits for any
   computed store:

       get_var_ref(pts)  get_var_ref(k)  swap  dup  is_undefined_or_null
       if_true8  swap  to_propkey  swap  swap  ...value...  put_array_el

   The shuffles keep the stack the same height, so a depth counter walks
   straight through them; the old "every opcode must be a push" test refused
   at the first `swap` and typed the array as a number. That is what made
   `realistic`'s top-level loop bail at put_array_el. */
static int whale_call_argc_at(const uint8_t *pc, int len, int k, int *is_ctor);

static int whale_feeds_array_use(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;
    int n = 0;
    int above = 0;      /* stack entries pushed on top of our value */

    /* 20, not 5: `pts[k] = makePoint(k, k + 1)` puts ten opcodes between the
       container read and put_array_el (the assignment-target dance plus the
       call), and the window has to reach the store or the container stays
       typed as a number. */
    while (k < len && n < 20) {
        int o = (int)pc[k];
        int s, np, npu;

        /* Our value is the container when the array opcode consumes it with
           exactly the index (or the index and the value) above it. */
        if (o == OP_get_length && above == 0)
            return 1;
        if (o == OP_get_array_el && above == 1)
            return 1;
        if (o == OP_get_array_el2 && above == 1)
            return 1;
        if (o == OP_put_array_el && above == 2)
            return 1;
        if (o == OP_put_array_el && above == 2)
            return 1;
        /* A call: our value is the callee only when it sits exactly argc slots
           down. `pts[k] = makePoint(...)` has the container far below the
           callee, so the call is nested inside the assignment and the walk
           continues with its net effect - the same rule
           whale_var_ref_feeds_call uses. */
        if (whale_is_call_op(o)) {
            int is_ctor = 0;
            int argc = whale_call_argc_at(pc, len, k, &is_ctor);
            int below;

            if (argc < 0)
                return 0;
            below = argc + (is_ctor ? 1 : 0);
            if (above == below)
                return 0;       /* our value is the callee: called, not indexed */
            if (below > above + 1)
                return 0;       /* it reaches below us without consuming us */
            /* the call pops its callee and argc arguments, pushes one result */
            above -= below;
            if (above < 0)
                above = 0;
            s = whale_op_size_of(o);
            if (s <= 0)
                return 0;
            k += s;
            n++;
            continue;
        }
        JS_WhaleOpArityAt(pc, len, k, &np, &npu);
        if (np < 0 || npu < 0)
            return 0;
        /* An opcode that reaches BELOW our value consumes it as an ordinary
           operand (arithmetic, a comparison) - never a container.

           `np > above` is too strict: `swap` pops two and pushes two, and with
           nothing above our value that reads as "pops below us" when all it
           does is reorder the top two. The question is how far below the top
           the opcode reaches, so the test is against `above + 1` - our own
           entry is allowed to be popped and pushed back. */
        if (np > above + 1)
            return 0;
        above += npu - np;
        if (above < 0)
            above = 0;
        s = whale_op_size_of(o);
        if (s <= 0)
            return 0;
        k += s;
        n++;
    }
    return 0;
}
/* How many arguments does the call opcode at `k` carry? -1 when the opcode is
   not one this can read (the caller then keeps its old answer).

   `whale_is_call_op` answers "is this value a function", which is a different
   question from "is it the callee here" - the whole reason this exists. */
static int whale_call_argc_at(const uint8_t *pc, int len, int k, int *is_ctor)
{
    int op = (int)pc[k];

    *is_ctor = 0;
    switch (op) {
    case OP_call0: return 0;
    case OP_call1: return 1;
    case OP_call2: return 2;
    case OP_call3: return 3;
    case OP_call_constructor:
        *is_ctor = 1;
        /* fall through: the argc operand sits where OP_call's does */
    case OP_call: case OP_tail_call:
        if (k + 2 >= len)
            return -1;
        return (int)whale_get_u16(pc + k + 1);
    default:
        return -1;
    }
}
/* Does the local `loc` travel only as a record - read for fields, and never as
   a number, a callee, an argument, or the value of a store?

   This is what makes `var p = points[i]; s = s + p.x + p.y` an object element
   rather than a numeric one. Without it the element read is compiled as a
   number, the first object element deopts, and eight deopts retire the entry
   for good - which is why `realistic` measured the interpreter.

   Every read has to be the receiver of a field access, and nothing else may
   write the local: a second store would let a different value in half way
   through the loop, and a numeric use anywhere would make the parked element
   read as 0. Refusing is the safe direction - the element then keeps the
   numeric reading it has always had. */
static int whale_loc_is_record_only(const uint8_t *pc, int len, int loc,
                                    int self_pos)
{
    int q = 0;

    /* A long body makes this quadratic (one scan per call site), and the shape
       it recognises is a small hot loop anyway. */
    if (len > 2000)
        return 0;
    while (q < len) {
        int qo = (int)pc[q];
        int qsz = whale_op_size_of(qo);
        int r, nsz, no;

        if (qsz <= 0 || q + qsz > len)
            return 0;
        if (whale_writes_local(qo, pc, q) == loc && q != self_pos)
            return 0;
        /* get_loc0_loc1 reads two locals and names only the pair, so a read
           through it cannot be attributed - refuse. */
        if (qo == OP_get_loc0_loc1)
            return 0;
        r = -1;
        if (qo >= OP_get_loc0 && qo <= OP_get_loc3)
            r = qo - OP_get_loc0;
        else if (qo == OP_get_loc8)
            r = (int)pc[q + 1];
        else if (qo == OP_get_loc)
            r = (int)whale_get_u16(pc + q + 1);
        if (r == loc) {
            nsz = qsz;
            if (q + nsz >= len)
                return 0;
            no = (int)pc[q + nsz];
            if (no != OP_get_field && no != OP_get_field2)
                return 0;
        }
        q += qsz;
    }
    return 1;
}

/* Is the value this instruction leaves on the stack used only as the *object*
   of a property read - `get_arg0 p; get_field x` for `p.x` - and nowhere as a
   number on the way there?

   `above` counts the entries stacked on top of ours, so the entry at
   `above == 0` is the one a `get_field` / `get_field2` reads as its receiver.
   Anything that reaches down to our entry (`np > above`: an arithmetic or
   comparison operand, a drop, a transform that overwrites the slot) proves it
   is not merely an object and refuses, as does a call that takes it as callee
   or argument. Branches, returns, throws and the end of the code refuse too:
   what merges at a jump target is not what a linear scan sees.

   The one store that is followed rather than refused is `put_loc N` with the
   value in hand: the local then has to be record-only for the whole body (see
   whale_loc_is_record_only), which is the `var p = points[i]` shape - the
   element is parked in a local and read for fields from there.

   Refusing is the safe direction - the value then keeps whatever type the
   existing classifier gave it, and an object use of a number deopts instead of
   computing something wrong. */
static int whale_feeds_obj_element(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;
    int n = 0;
    int above = 0;      /* stack entries pushed on top of our value */

    while (k < len && n < 20) {
        int o = (int)pc[k];
        int s, np, npu, store;

        if (o == OP_get_field || o == OP_get_field2) {
            if (above == 0)
                return 1;   /* ours is the object this read applies to */
        } else if (whale_is_call_op(o)) {
            int is_ctor = 0;
            int argc = whale_call_argc_at(pc, len, k, &is_ctor);
            int callee_up;

            if (argc < 0)
                return 0;
            /* `new F(...)` is `get F; dup; <args>; call_constructor`, so its
               callee sits one slot higher than a plain call's. */
            callee_up = argc + (is_ctor ? 1 : 0);
            if (above <= callee_up)
                return 0;   /* ours is the callee or one of the arguments */
            /* the call drops its callee and arguments, pushes one result */
            above -= is_ctor ? argc + 1 : argc;
            s = whale_op_size_of(o);
            if (s <= 0)
                return 0;
            k += s;
            n++;
            continue;
        } else {
            switch (o) {
            /* A method call's receiver is read by call_method, not by a field
               read; and the path past a branch is not provable. */
            case OP_call_method: case OP_tail_call_method:
            case OP_tail_call:
            case OP_goto: case OP_goto8: case OP_goto16:
            case OP_if_true: case OP_if_true8:
            case OP_if_false: case OP_if_false8:
            case OP_return: case OP_return_undef:
            case OP_throw: case OP_throw_error:
            case OP_gosub: case OP_ret: case OP_catch:
                return 0;
            default:
                break;
            }
        }
        /* `var p = <element>`: the element goes into a local, and every use of
           that local is a field read. That is a record, not a number - check
           the local's whole lifetime before believing it. */
        s = whale_op_size_of(o);
        if (s <= 0)
            return 0;
        store = whale_store_local(pc, len, k, s);
        if (store >= 0 && above == 0)
            return whale_loc_is_record_only(pc, len, store, k);
        JS_WhaleOpArityAt(pc, len, k, &np, &npu);
        if (np < 0 || npu < 0)
            return 0;
        /* Reaching our entry means it is consumed here - as an arithmetic or
           comparison operand, or overwritten by the result. put_field /
           define_field pop two, so this also refuses when ours is the
           receiver or the value of a store. */
        if (np > above)
            return 0;
        above += npu - np;
        k += s;
        n++;
    }
    return 0;
}
static int whale_var_ref_feeds_call(const uint8_t *pc, int len, int pos, int sz)
{
    int k = pos + sz;
    int n = 0;

    /* The window is scanned with the operand stack tracked, not blind. A value
       read as a call target stays on the stack until the call opcode pops it as
       the callee, so growing the stack never disproves anything - a real
       argument list of any length still resolves. What does disprove it is any
       opcode that consumes the value as an ordinary operand first: `r % 97`
       needs one such opcode, and reading r as a call target typed the mod's
       operand SELF, which refused the whole function. Twelve instructions was
       not enough for `createElement(i % 5, { id: i, cls: "c" + (i % 3) })` and
       still is not, because that shape is a live callee under three arguments;
       the window only bounds the cost now. Erring towards 1 remains safe: a
       number parked in a slot still works, it just costs a round trip. */
    int above = 0;   /* values still stacked on top of ours */

    while (k < len && n < 48) {
        int o = (int)pc[k];
        int s = whale_op_size_of(o);
        int np, npu;

        if (s <= 0)
            return 0;
        if (whale_is_call_op(o)) {
            int is_ctor = 0;
            int argc = whale_call_argc_at(pc, len, k, &is_ctor);

            if (argc < 0)
                return 0;
            /* Our value is popped by this call when it sits exactly in the
               callee slot. If it sits below, the call is nested inside our
               argument list - `total(build(2000))` reads `total`, then pushes
               the result of an inner call - so the scan continues with the
               call's effect on the stack applied.

               `new F(...)` is `get_var F; dup; <args>; call_constructor`, so
               the copy of F that stays under the arguments is one more slot:
               the callee position is `argc + 1` up, and the call pops
               `argc + 2` and pushes one. */
            int callee_up = argc + (is_ctor ? 1 : 0);

            if (above == callee_up)
                return 1;
            if (above < callee_up)
                return 0;   /* our value is one of the arguments, not the callee */
            above -= callee_up;
            k += s;
            n++;
            continue;
        }
        JS_WhaleOpArityAt(pc, len, k, &np, &npu);
        if (np < 0 || npu < 0)
            return 0;
        if (npu < np && np > above)
            return 0;   /* consumed here as an operand - never a callee */
        above += npu - np;
        k += s;
        n++;
    }
    return 0;
}

static int whale_type_is_num(int t)
{
    /* WHALE_T_I32 counts as a number: it only adds the knowledge that the value
       is already an in-range int32. IBIT is the same promise in bare-int form
       (a bitwise result without the `(double)` wrapper). */
    return t == WHALE_T_NUM || t == WHALE_T_BOOL || t == WHALE_T_I32 ||
           t == WHALE_T_ICONST || t == WHALE_T_IBIT;
}

/* An int-clean operand: its value is already an int32, so a bitwise op can
   consume it with at most a cast - and when every operand of a bitwise op is
   int-clean the whole op can stay a bare int expression (WHALE_T_IBIT). */
static int whale_type_is_intclean(int t)
{
    return t == WHALE_T_I32 || t == WHALE_T_ICONST || t == WHALE_T_IBIT;
}

/* Would a back edge carrying type `cv` into a loop head that was typed `sv`
   (and whose body has already been emitted against `sv`) be unsound?

   The head snapshot comes from the entry edge. A loop body that changes the
   type of a local - `for (...) s = "x"` turns s from NUM into VAL, `r = {v:i}`
   turns r from NUM into VAL/STRUCT - arrives at the head with a different type
   than the one the body was emitted for. The generated code then reads the
   head's variable as a number on the exit edge and answers 0/NaN.

   The merge at the head target runs only for `!seen[pos]`, so the back edge
   never reaches it. Compare here instead and refuse the function: the
   interpreter is correct, and a silent wrong answer is not an option. */
static int whale_backedge_type_conflict(int sv, int cv)
{
    if (sv == cv)
        return 0;
    if (sv == WHALE_T_UNKNOWN || cv == WHALE_T_UNKNOWN)
        return 0;                       /* the merge already widened it */
    if (whale_type_is_num(sv) && whale_type_is_num(cv))
        return 0;                       /* num hint differences are fine */
    /* Two object-like readings of the same slot are the shape the loop-head
       merge already handles (`st = setField(st, ...)`: STRUCT(0) against
       VAL(0), the back edge's store is newer). Only a number on one edge and
       a reference on the other is the case the body cannot have been emitted
       for. */
    if (WHALE_IS_OBJLIKE(sv) && WHALE_IS_OBJLIKE(cv))
        return 0;
    return 1;
}

/* numeric binary opcode -> C operator. Returns NULL when the opcode is not a
   plain numeric binary op (the emitter then refuses to JIT the function).
   `*is_cmp` tells the caller whether the result is a boolean. */
static int whale_binop_op(int op, int *is_cmp)
{
    *is_cmp = 0;
    switch (op) {
    case OP_add: return JS_OP_ADD;
    case OP_sub: return JS_OP_SUB;
    case OP_mul: return JS_OP_MUL;
    case OP_div: return JS_OP_DIV;
    case OP_lt:  *is_cmp = 1; return JS_OP_LT;
    case OP_lte: *is_cmp = 1; return JS_OP_LE;
    case OP_gt:  *is_cmp = 1; return JS_OP_GT;
    case OP_gte: *is_cmp = 1; return JS_OP_GE;
    case OP_eq: case OP_strict_eq:   *is_cmp = 1; return JS_OP_EQ;
    case OP_neq: case OP_strict_neq: *is_cmp = 1; return JS_OP_NE;
    default: return -1;
    }
}
/* A conditional jump seen from the instruction before it: opcode, target and
   polarity, or 0 when the next instruction is not one. Lets a comparison fold
   itself into the branch (`cmp; if` -> one `if (!(a<b)) goto`) instead of
   materialising a boolean double first. */
static int whale_next_is_branch(const uint8_t *pc, int len, int pos, int sz,
                                int *tgt_out, int *is_true_out, int *isz_out)
{
    int nop, ntgt, nis_true, nisz;

    if (pos + sz >= len)
        return 0;
    nop = pc[pos + sz];
    if (nop == OP_if_false8 || nop == OP_if_true8) {
        nis_true = (nop == OP_if_true8);
        ntgt = pos + sz + 1 + (int8_t)pc[pos + sz + 1];
        nisz = 2;
    } else if (nop == OP_if_false || nop == OP_if_true) {
        nis_true = (nop == OP_if_true);
        ntgt = pos + sz + 1 + (int32_t)whale_get_u32(pc + pos + sz + 1);
        nisz = 5;
    } else {
        return 0;
    }
    if (ntgt < 0 || ntgt > len)
        return 0;
    *tgt_out = ntgt;
    *is_true_out = nis_true;
    *isz_out = nisz;
    return 1;
}
/* A fused compare+branch consumes the branch instruction without emitting the
   label that belongs at its position. That is fine only when nothing jumps to
   the branch itself; when something does (`if (a) b = 1; else if (c) ...`
   compiles to a branch that is also a jump target), the label must still be
   defined or the unit fails to parse with "label used but not defined".

   Returns 1 when the span [from, to) is free of jump targets. */
static int whale_fuse_span_clear(const uint8_t *targets, int from, int to)
{
    int k;

    for (k = from; k < to; k++)
        if (targets[k])
            return 0;
    return 1;
}

/* A load-like opcode, resolved. The emitter needs two steps because the
   peepholes must look at two loads before deciding what to emit, and tokens
   cannot be pushed speculatively. */
enum {
    WLD_SLOT = 0,  /* local: L<idx> */
    WLD_ARG = 1,   /* argument: A<idx> */
    WLD_INT = 2,   /* integer constant in cval */
    WLD_REAL = 3,  /* floating constant in cval */
};

/* A token range in the folding workspace that produces one value. inv means
   every leaf is loop-invariant (a literal, a parameter, or a constant local):
   the value is the same on every iteration, so a materialisation inside a
   loop body can go before the loop instead. Set only where the source is
   known (literal pushes, get_arg, constant-local reads); binop takes the AND
   of its operands. Everything else defaults to 0, which is always safe. */
typedef struct { int off, len; uint8_t inv; } WhaleVExpr;

/* A local can be deferred like a stack slot (see the deferred-locals note next
   to the helpers). Declared here because whale_load_analyze() below has to know
   whether a local currently holds a pending expression rather than a value. */
typedef struct WhaleLocal {
    WhaleVExpr expr;
    uint8_t    live;    /* 1 = pending expression, 0 = read the variable */
    uint8_t    used;    /* the pending expression has been inlined once */
} WhaleLocal;

static WhaleLocal *whale_lmem;

/* Int-region mirrors, indexed by local: 1 = local d runs on a C `int` mirror
   (I<d>) inside the recognised loop, 0 = plain double path. Valid only when
   whale_int_ok is set (exactly one int-region in the function); zeroed per
   compilation next to the loop scans. Up here (not with the other loop
   state) because whale_load_analyze() below must refuse mirror reads. */
static uint8_t whale_int_mirror[WHALE_JIT_MAX_SLOTS];
static int whale_int_ok;
/* Set when the int mirror covers a local the emitter's ordinary loop lowering
   cannot keep in a register - an accumulator, not just the induction variable.
   That is what makes the mirror worth a backend that honours it. */
static int whale_int_worth;
/* 1 while the emit position is inside the recognised int-region loop. The
   mirror is a function-level table, but it describes ONE loop: using it in any
   other loop of the same function reads a mirror that loop never wrote.
   Measured (arr_build): two loops, the second starts `i = 0` into L1 while its
   head test read the I1 the first loop left at 500, so the loop ran zero times
   and the function returned 0. */
static int whale_int_in;
static int whale_int_head;
static int whale_int_exit;
static int whale_int_g;
static int whale_int_need_guard;
static int whale_int_k_arg;
/* Per-argument representation flags of the compilation in progress, or NULL.
   A parameter that travels in an object slot is not a load of A<idx>: the
   wrapper binds it into the slot and never writes An[idx], so emitting the
   double variable reads uninitialised stack. The prologue, the peephole loader
   and the loop recognisers ask this instead of assuming every used argument is
   a double. Set once the flags are final, before any of them run. */
static const uint8_t *whale_arg_objs;
static const uint8_t *whale_arg_arrs;
static const uint8_t *whale_arg_vals;

static int whale_arg_in_slot(int i)
{
    return whale_arg_objs && i >= 0 &&
           (whale_arg_objs[i] || whale_arg_arrs[i] || whale_arg_vals[i]);
}
/* Current loop-buffer depth (the WhaleLoop stack itself stays below with the
   other loop state). Needed here for the same mirror refusal: outside any
   loop the exit edge has boxed the mirror back, so a plain L read is right. */
static int whale_loop_depth;

/* May local idx be read as the variable `L<idx>` by a peephole?

   Two cases say no, and both are about the value living somewhere else right
   now:

   - the local holds a pending expression (whale_lmem[idx].live): `L<idx>` is
     the stale value, and the switch path's local_inline() emits the right one;
   - the local runs on an int-region mirror inside the loop: the loop reads and
     steps `I<idx>`, so naming `L<idx>` reads a variable the loop never writes.
     Measured on `a = (a + i) & 0xffff`: the fused two-local peephole emitted
     `L0 + L1` while the loop ran on I1, so the sum used i == 0 on every trip
     and the third call answered 1 instead of 781.

   A constant local is exempt: it reads as its literal either way, so there is
   nothing stale or mirrored to protect. */
static int whale_loc_read_refused(int idx, int var_count, const uint8_t *loc_c)
{
    if (idx < 0 || idx >= var_count)
        return 0;
    if (loc_c && loc_c[idx])
        return 0;
    if (whale_lmem && whale_lmem[idx].live)
        return 1;
    if (whale_int_ok && idx < WHALE_JIT_MAX_SLOTS && whale_int_mirror[idx] &&
        whale_int_in)
        return 1;
    return 0;
}

/* Decide what this load means. Returns 0 if it is not a simple load. */
static int whale_load_analyze(const JSWhaleFuncInfo *info, const uint8_t *pc, int pos, const whale_ty_t *cur,
                              int var_count, const uint8_t *loc_c, const double *loc_cv,
                              int *len_out, int *type_out, int *kind_out, int *idx_out, double *cval_out)
{
    int op = pc[pos];

    *len_out = whale_op_size_of(op);
    *type_out = WHALE_T_NUM;
    *kind_out = WLD_INT;
    *idx_out = 0;
    *cval_out = 0;
    switch (op) {
    case OP_push_minus1:
        *cval_out = -1;
        return 1;
    case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
    case OP_push_4: case OP_push_5: case OP_push_6: case OP_push_7:
        *cval_out = (double)(op - OP_push_0);
        return 1;
    case OP_push_i8:
        *cval_out = (double)(int)(int8_t)pc[pos + 1];
        return 1;
    case OP_push_i16:
        *cval_out = (double)(int)(int16_t)whale_get_u16(pc + pos + 1);
        return 1;
    case OP_push_i32:
        *cval_out = (double)(int)(int32_t)whale_get_u32(pc + pos + 1);
        return 1;
    case OP_push_true:
        *type_out = WHALE_T_BOOL;
        *cval_out = 1;
        return 1;
    case OP_push_false:
        *type_out = WHALE_T_BOOL;
        *cval_out = 0;
        return 1;
    case OP_get_loc0: case OP_get_loc1: case OP_get_loc2: case OP_get_loc3:
    case OP_get_loc8:
    case OP_get_loc:
        {
            int idx = (op == OP_get_loc8) ? (int)pc[pos + 1] :
                      (op == OP_get_loc) ? (int)whale_get_u16(pc + pos + 1) :
                      op - OP_get_loc0;
            int tt = (idx >= 0 && idx < var_count) ? cur[idx] : WHALE_T_UNKNOWN;

            if (tt == WHALE_T_UNKNOWN)
                return 0;
            /* A local whose value is still a pending expression must not be
               read as `L<idx>` here - that would be the stale value. Refuse, so
               the switch path goes through local_inline() instead. Same for an
               int-region mirror inside the loop, which runs on I<idx>.
               See whale_loc_read_refused. */
            if (whale_loc_read_refused(idx, var_count, loc_c))
                return 0;
            *type_out = tt;
            /* constant propagation: a local written exactly once with a
               compile-time constant is that constant everywhere afterwards */
            if (idx >= 0 && idx < var_count && loc_c && loc_c[idx]) {
                *kind_out = WLD_REAL;
                *cval_out = loc_cv[idx];
            } else {
                *kind_out = WLD_SLOT;
                *idx_out = idx;
            }
            return 1;
        }
    case OP_push_const:
    case OP_push_const8:
        {
            int idx = (op == OP_push_const8) ? (int)pc[pos + 1] : (int)whale_get_u32(pc + pos + 1);
            JSValue c;
            int ct;

            if (!info || idx < 0 || idx >= info->cpool_count)
                return 0;
            c = info->cpool[idx];
            ct = JS_VALUE_GET_TAG(c);
            if (ct == JS_TAG_INT) {
                *cval_out = (double)JS_VALUE_GET_INT(c);
                return 1;
            }
            if (JS_TAG_IS_FLOAT64(ct)) {
                *cval_out = JS_VALUE_GET_FLOAT64(c);
                /* must say WLD_REAL: the default kind is WLD_INT, and
                   whale_load_emit() would then truncate the literal to int
                   (1.5 -> 1) and every float constant in the function would be
                   silently wrong. */
                *kind_out = WLD_REAL;
                return 1;
            }
            return 0; /* strings / bigints: not our shape */
        }
    case OP_get_arg0: case OP_get_arg1: case OP_get_arg2: case OP_get_arg3:
    case OP_get_arg:
        {
            int ai = (op == OP_get_arg) ? (int)whale_get_u16(pc + pos + 1) : op - OP_get_arg0;

            /* A parameter in an object slot is not the double A<ai>; there is
               no such variable. Refuse so the switch path emits the slot read. */
            if (whale_arg_in_slot(ai))
                return 0;
            *kind_out = WLD_ARG;
            *idx_out = ai;
            return 1;
        }
    default:
        return 0;
    }
}

/* push the resolved load as tokens */
static void whale_load_emit(int kind, int idx, double cval)
{
    switch (kind) {
    case WLD_SLOT: wt_slot("L", idx); break;
    case WLD_ARG:  wt_slot("A", idx); break;
    case WLD_INT:  wt_int((int)cval); break;
    default:       wt_num(cval); break;
    }
}

/* Opcode name for diagnostics, built from the same table the enum uses so it
   can never drift from the interpreter's numbering (the temp opcodes are named
   too, shifted by OP_TEMP_START as the enum does). */
static const char *whale_op_name(int op)
{
    static const char *def_names[] = {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f) #id,
#define def(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef def
#undef DEF
#undef FMT
    };
    static const char *tmp_names[] = {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f)
#define def(id, size, n_pop, n_push, f) #id,
#include "quickjs-opcode.h"
#undef def
#undef DEF
#undef FMT
    };

    if (op >= 0 && op < OP_COUNT)
        return def_names[op];
    if (op >= OP_TEMP_START && op <= OP_TEMP_END)
        return tmp_names[op - OP_TEMP_START];
    return "?";
}

/* =====================================================================
 * Expression folding
 *
 * A stack slot is not written into a C variable until something forces it to
 * be. The generator instead keeps the token sequence that produces the value,
 * so a chain like
 *     s = s * c + k;
 * comes out as one C statement instead of four. That is worth a lot here:
 * TinyCC has no register allocator and spills at every statement boundary.
 *
 * Two buffers, both owned by this file:
 *   gw_*   append-only workspace - every encoder call lands here. A value
 *          expression is a [off,len) range into it, and because it only ever
 *          grows those ranges stay valid, so a value can be inlined again.
 *   go_*   the finished stream in final order. A statement is committed by
 *          copying its token range here; JS_WhaleTokCommit() then hands go_*
 *          to the parser.
 *
 * A statement's tokens are contiguous in gw_* (its inline copies are appended
 * as it is emitted), so committing is one copy of [mark, now).
 * ===================================================================== */
/* Both buffers grow on demand. They used to be fixed at 32768 and a function
   with more than that many tokens was refused - which is a real function (a
   1200-statement body is ordinary generated code) losing its JIT entirely.
   gw_* holds every token of the function so far, because a folded expression is
   written here first and committed from here; it is never reclaimed, so its
   size is the whole function's token count, not one statement's. */
#define WHALE_TOK_INIT 32768
/* How large a loop body may be before the unrollers decline to expand it. This
   is a size-of-the-transformation limit, not a buffer limit: the buffers grow,
   but expanding an N-token body 8 times is 8N tokens and past a point the
   expansion costs more than the loop. */
#define WHALE_UNROLL_MAX 32768
/* How many `_wsv[]` slots the prologue declares beyond stack_size: one per name
   fold_materialize can hand out, plus the canonical per-slot names an inlined
   body uses.


   This is a *stack* array, and the cap here used to be 320 because a frame
   over one page needs a Windows stack probe that TinyCC did not generate - a
   function whose tail pushed the frame past 4KB could not be compiled at all.
   That is fixed in x86_64-gen.c: the probed prologue now builds its own frame
   and calls the probe only to touch the pages, so a frame of any size is legal.
   What is left is a sanity bound - one slot per opcode of the function is the
   true ceiling, and this covers every real function with room to spare while
   keeping a pathological one from reserving megabytes of stack. */
#define WHALE_VTAIL_STACK_MAX 8192
#define WHALE_VTAIL(len) \
    ((len) > WHALE_VTAIL_STACK_MAX ? WHALE_VTAIL_STACK_MAX : (len))

static int    *gw_tok;
static double *gw_num;
static int    gw_cap;
static int    *go_tok;
static double *go_num;
static int    go_len;
static int    go_cap;

/* Where committed statements land. Normally the finished stream; while a loop
   body is being buffered it points at that loop's own buffer instead, so the
   whole body can be worked on before it is handed on. */
static int    *whale_out_tok;
static double *whale_out_num;
static int    *whale_out_len;
/* Capacity of whichever buffer whale_out_* names, so a commit can grow it. */
static int    *whale_out_cap;
/* Which buffer whale_out_* names, so a growth can update its owner as well as
   the working pointer: 0 = go_*, n > 0 = whale_loops[n - 1]. Without this the
   realloc left go_tok / l->tok aimed at the freed block. */
static int     whale_out_owner;
/* The inlined callee body's own output buffer (see whale_inline_body). Declared
   here because whale_out_reserve() has to repoint it on growth: it is the
   owner when whale_out_owner is negative. */
static int    *whale_inline_tok;
static double *whale_inline_num;
/* A conditional jump whose target label is the next thing emitted is no jump:
   `if (c) goto L; L:` runs L either way, and `c` here is a pure expression (a
   slot read, a comparison), so both can go. QuickJS produces this shape around
   the nil check that fronts a typed-array access, which put a
   JS_WhaleObjSlotIsNil call on every element of sieve's inner loop.

   The test is the token-stream length, not the bytecode distance: `tgt` and
   `pos` can sit several non-emitting instructions apart. If nothing was
   emitted between the jump and the label, `whale_out_len` is unchanged and the
   jump is provably the last thing in the stream, so truncating back to
   `expire_before` removes exactly it and nothing else. Length only grows, so a
   match cannot miss an intervening emission. */
static int whale_selfjump_tgt = -1;   /* -1: no candidate */
static int whale_selfjump_after;      /* output length right after the jump */
static int whale_selfjump_before;     /* output length right before it */
/* Which buffer whale_selfjump_after indexes. Inlining redirects whale_out_len
   at whale_inline_len while a callee body is being built, and the lengths of
   two different buffers can coincide - comparing them without this would
   truncate the wrong one. */
static int *whale_selfjump_buf;

/* ---- loop buffering ------------------------------------------------------
 * A loop body is built in its own buffer and emitted in one go. Nothing is
 * optimised here yet - this is the plumbing that makes it possible, because
 * hoisting a loop invariant or unrolling both need to rearrange code that has
 * not been handed on already. Nesting uses a small stack.
 */
#define WHALE_LOOP_MAX 4
/* The body buffer has to be as large as the output it stands in for, and that
   is now unbounded: a loop body is a slice of a function's token stream, so it
   grows on demand like go_* does (see whale_out_reserve). */

typedef struct WhaleLoop {
    int    *tok;
    double *num;
    int     cap;
    int     len;
    int     head_pos;       /* bytecode offset of the loop head */
    int     back_pos;       /* ...of the backward jump that closes the body */
} WhaleLoop;

static WhaleLoop whale_loops[WHALE_LOOP_MAX];
/* Loop-level stability table for the current compilation. */
static uint8_t *whale_loop_stable_tab;
/* 1 when the current emit position sits inside a shape-stable loop body
   (notes <114>). The table is filled once per compilation next to the
   shape_stable computation; the pointer below publishes it to emit time
   (NULL outside gen, cleared with the table at out:). */
static int whale_loop_stable_here(void)
{
    if (whale_loop_stable_tab && whale_loop_depth > 0) {
        int hd = whale_loops[whale_loop_depth - 1].head_pos;

        if (hd >= 0)
            return whale_loop_stable_tab[hd] ? 1 : 0;
    }
    return 0;
}
/* (whale_loop_depth lives above, next to whale_lmem: the load analyser
   needs it before this point in the file.) */
/* Per loop head: which locals its body writes. Indexed [head * n + d], built
   once before the emit pass walks the bytecode. A variable read inside the
   loop is loop-invariant when its bit is clear - the back edge re-runs the
   whole body, so "written anywhere in the body" is exactly "not the same on
   the next trip". Locals can only be written through these opcodes (a local
   is a double, there is no aliasing), which makes the scan complete. */
enum { WHALE_WRITE_COUNTER = 1, WHALE_WRITE_VALUE = 2 };
static uint8_t *whale_loop_written;
static int whale_loop_wn;   /* locals per head entry (var_count) */
/* Set when any loop body contains a call: local pinning is then off (a pin
   spanning a call pays spill+reload per call for zero net gain). */
static int whale_loop_has_call;
/* Set when any loop body creates an object (OP_object) or stores into an
   object-holding local (a second object identity landing in the same slot
   would reshape it): VAL-slot field caches are then not stable. Zeroed per
   compilation next to the loop scans. */
static int whale_loop_shape_dirty;
/* Set when a real bytecode call sits inside a loop body. Unlike has_call
   (which also fires for opcodes that merely lower to numeric helpers like
   fmod/ObjShape - harmless to object shapes), only a bytecode call can hand
   an object out to user code that reshapes it. VAL-slot stability consults
   this, not has_call: every object loop lowers field access to helpers, so
   gating on has_call would close stability for exactly the loops it helps. */
static int whale_loop_has_bcall;
/* Reuse-loop head -> _wsc.ru[] index (4 cap). Assigned on first use per
   compilation; a fifth reuse loop keeps per-trip allocation. Zeroed per
   compilation next to the loop scans (a stale head would reuse the wrong
   slot's mark). */
static int whale_reuse_map[4];
static int whale_reuse_n;
static int whale_reuse_ridx(int head)
{
    int i;

    for (i = 0; i < whale_reuse_n && i < 4; i++)
        if (whale_reuse_map[i] == head)
            return i;
    if (whale_reuse_n >= 4)
        return -1;
    whale_reuse_map[whale_reuse_n] = head;
    return whale_reuse_n++;
}
/* Per-local heat inside loop bodies (reads + 2*writes, accumulated over all
   loops): the ELS decision pins the hottest ones. Indexed by local number,
   zeroed before each compilation's scan. */
static int whale_loop_heat[WHALE_JIT_MAX_SLOTS];
/* (whale_int_mirror and friends live above, next to whale_lmem: the load
   analyser below needs them before this point in the file.) */

/* Presence-flag check dedup, one straight-line segment at a time. Bit col of
   the innermost open loop's word means "sp[col] is already proven 1 on this
   path" - by an earlier check or by a store that set it. A later read of the
   same column then skips its `if (!sp[col])` branch. Sound because sp[] only
   ever goes 0->1 (stores set, nothing clears except a fresh OP_object, which
   resets the words outright), and because the word resets at every jump
   target - so a set bit always dominates the read it excuses. In particular a
   check inside one `if` branch never excuses a read after the join. */
static unsigned whale_sp_seen[WHALE_LOOP_MAX];

static int whale_sp_known(int col)
{
    if (col < 0 || col >= 32)
        return 0;
    if (whale_loop_depth <= 0 || whale_loop_depth > WHALE_LOOP_MAX)
        return 0;
    return (whale_sp_seen[whale_loop_depth - 1] & (1u << col)) != 0;
}

static void whale_sp_note(int col)
{
    if (col < 0 || col >= 32)
        return;
    if (whale_loop_depth <= 0 || whale_loop_depth > WHALE_LOOP_MAX)
        return;
    whale_sp_seen[whale_loop_depth - 1] |= 1u << col;
}

/* A new straight-line segment starts: nothing is proven on it yet. */
static void whale_sp_reset(void)
{
    if (whale_loop_depth <= 0 || whale_loop_depth > WHALE_LOOP_MAX)
        return;
    whale_sp_seen[whale_loop_depth - 1] = 0;
}

/* A fresh object clears every presence flag, on every open level: a check
   proven before the creation says nothing about the new object. Creation is
   rare (literals live before loops), so wiping all levels is cheap. */
static void whale_sp_reset_all(void)
{
    int d;

    for (d = 0; d < WHALE_LOOP_MAX; d++)
        whale_sp_seen[d] = 0;
}

/* Is local idx loop-invariant at the current position: never written inside
   the innermost loop being generated? Outside any loop the answer does not
   matter (nothing hoists there), so it reads 0. Only the innermost loop is
   consulted: hoisting moves the value to the directly enclosing output, where
   it is recomputed once per outer trip - correct even if an outer loop body
   writes the local. */
static int whale_local_invariant(int idx)
{
    int head;

    if (idx < 0 || idx >= whale_loop_wn)
        return 0;
    if (whale_loop_depth <= 0 || !whale_loop_written)
        return 0;
    head = whale_loops[whale_loop_depth - 1].head_pos;
    if (head < 0)
        return 0;
    return !whale_loop_written[(size_t)head * whale_loop_wn + idx];
}

/* Function loop count for the pin gate below (fold_materialize has no info).
   Set once per compilation next to the loop scans. */
static int whale_emit_loop_count;
/* Small-trip-count unrolling: per-head trip count (0 = do not unroll), the
   induction local, and the head test's exit. Indexed by bytecode head
   position like loop_back[]; allocated with it, filled once before the
   emit pass, freed with the rest at out:. */
/* Memset-able loop descriptor: `for (g = C0; g <= K / g < K; g++) arr[g] = C`.
   Filled by whale_loop_memset_of (0 = not this shape). The array's TAU8 slot
   is NOT resolved here (pass 1 has no types) - loop_end confirms the body
   really is a TAU8 store before emitting the call. The bound K is either a
   literal (k_is_arg = 0, k = value) or a parameter (k_is_arg = 1, k_arg =
   its index, read as An[] at run time). */
typedef struct {
    int g;        /* induction local */
    double c0;    /* start (a literal) */
    double k;     /* bound literal (when k_is_arg == 0) */
    int k_is_arg; /* bound is parameter k_arg */
    int k_arg;    /* bound parameter index */
    int le;       /* 1 = `<=` (inclusive), 0 = `<` */
    double c;     /* stored value (a 0..255 integer literal) */
    int exitp;    /* head test's exit */
} WhaleMemsetLoop;

/* Count-reduction loop descriptor: `for (g = C0; g <= K; g++) if (arr[g])
   acc++` over a Uint8Array. Filled by whale_loop_count_of (ok = recognised).
   Like the memset descriptor, the array slot is confirmed from the body
   tokens at loop_end, never here. */
typedef struct {
    int ok;       /* recognised (calloc zeroes impersonate local 0) */
    int g;        /* induction local */
    int acc;      /* accumulation local (inc_loc target, != g) */
    double c0;    /* start (a literal) */
    double k;     /* bound literal (when k_is_arg == 0) */
    int k_is_arg; /* bound is parameter k_arg */
    int k_arg;    /* bound parameter index */
    int le;       /* 1 = `<=` (inclusive), 0 = `<` */
    int exitp;    /* head test's exit */
} WhaleCountLoop;

static WhaleMemsetLoop *whale_loop_memset;
static WhaleCountLoop *whale_loop_countrec;

/* In-loop object-reuse descriptor: a loop body that builds exactly one fresh
   object (`OP_object` + numeric define/put_field only) and parks it into a
   write-only array (no element/length reads of that array anywhere, no call,
   no return/global store of either). The object slot is then reused across
   trips: first trip builds (ObjNew + Define = transition + store), steady
   trips only store values (StoreValue, shape unchanged, no transition, no
   prop-array growth). The parked array keeps length semantics (ArrSetVal
   stays); only the per-trip allocation dies. Like memset/count, the array
   slot is confirmed from the body tokens at emit time, never here. */
typedef struct {
    int ok;       /* recognised (calloc zeroes impersonate head 0) */
    int objpos;   /* OP_object position (the reused slot's creation site) */
    int arrpos;   /* put_array_el position (the parking store) */
    int ridx;     /* _wsc.ru[] index (assigned at fill time, per head) */
} WhaleReuseLoop;

static WhaleReuseLoop *whale_loop_reuse;
static int *whale_loop_trip;
static int *whale_loop_trip_g;
static int *whale_loop_trip_exit;

/* Integer-region loop descriptor: `for (g = 0; g < K; g++) <int-pure body>`.
   The induction local g and every `put_loc v` whose value is produced by an
   int bitwise op get a C `int` mirror (I<d>) for the whole loop trip: reads
   and writes inside the loop run on the mirror with zero conversion, and the
   exit edge boxes each mirror back once (`L<d> = (double)I<d>`). The bound K
   is a literal (<= 2^30, so `I<g>++` can never overflow) or a parameter (then
   need_guard = 1 and the entry emits `if (K > 2^30) deopt`). `<=` is not taken
   yet (exit value g = K+1 needs the same boxing, just unwired).

   Only the narrow shape is recognised: `g = 0` right before the head, head
   test `get_loc g; X; lt; if_false exit`, `inc_loc g` at back-2, `goto head`
   at back, no call, no other write to g, no exit except the head test's, and
   every mirror candidate written only by int-producing puts and read only
   next to bitwise consumers (see the triple check below). Anything else
   refuses and the loop is emitted as before. */
typedef struct {
    int ok;       /* recognised (calloc zeroes impersonate local 0) */
    int g;        /* induction local */
    double k;     /* bound literal (when k_is_arg == 0) */
    int k_is_arg; /* bound is parameter k_arg */
    int k_arg;    /* bound parameter index */
    int exitp;    /* head test's exit */
    int need_guard; /* bound is a parameter: entry guard required */
    uint8_t mirror[WHALE_JIT_MAX_SLOTS]; /* 1 = int mirror (g + int-pure puts) */
} WhaleIntLoop;

static WhaleIntLoop *whale_loop_intreg;

/* A small integer literal push at pos: value in *out, length in *ln. Only the
   immediate forms (push_0..7/i8/i16); the constant pool is needless here. */
static int whale_push_lit(const uint8_t *pc, int len, int pos, double *out, int *ln)
{
    int op;

    if (pos < 0 || pos >= len)
        return 0;
    op = pc[pos];
    if (op >= OP_push_0 && op <= OP_push_7) {
        *out = (double)(op - OP_push_0);
        *ln = 1;
        return 1;
    }
    if (op == OP_push_i8 && pos + 1 < len) {
        *out = (double)(int)(int8_t)pc[pos + 1];
        *ln = 2;
        return 1;
    }
    if (op == OP_push_i16 && pos + 2 < len) {
        *out = (double)(int)(int16_t)whale_get_u16(pc + pos + 1);
        *ln = 3;
        return 1;
    }
    if (op == OP_push_minus1) {
        *out = -1;
        *ln = 1;
        return 1;
    }
    return 0;
}

/* A get_loc at pos: local index in *out, length in *ln. */
static int whale_get_loc_at(const uint8_t *pc, int len, int pos, int var_count,
                            int *out, int *ln)
{
    int op, idx = -1, l = 0;

    if (pos < 0 || pos >= len)
        return 0;
    op = pc[pos];
    if (op >= OP_get_loc0 && op <= OP_get_loc3) {
        idx = op - OP_get_loc0;
        l = 1;
    } else if (op == OP_get_loc8 && pos + 1 < len) {
        idx = (int)pc[pos + 1];
        l = 2;
    } else if (op == OP_get_loc && pos + 2 < len) {
        idx = (int)whale_get_u16(pc + pos + 1);
        l = 3;
    } else {
        return 0;
    }
    if (idx < 0 || idx >= var_count)
        return 0;
    *out = idx;
    *ln = l;
    return 1;
}

/* Trip count of the loop [head, back], or 0. Recognises only
   `g = 0; head: ... g < K ...; inc g; goto head` with K <= 8, a single
   incrementing write, no call, and no exit except the head test's. Every
   rejection is conservative: an unrecognised loop is emitted as before. */
static int whale_loop_trip_of(const uint8_t *pc, int len, int head, int back,
                              int var_count, const int *loop_back,
                              const uint8_t *targets,
                              const int *call_pos, int call_n,
                              int *g_out, int *exit_out)
{
    int g = -1, gl = 0, kl = 0, cond, ifop, exitp = -1;
    double kv = 0;
    int q, qsz, writes = 0;

    (void)targets;   /* the entry check scans the whole function instead */

    if (head < 0 || back <= head || back >= len)
        return 0;
    /* back edge is `...; inc_loc g; goto head` with the goto at `back`.
       Target = opcode offset + 1 + displacement (the interpreter's pc points
       at the operand when it adds, same as pass 1's loop_back fill). */
    {
        int nop = pc[back], ntgt = -1;

        if (nop == OP_goto8 && back + 1 < len)
            ntgt = back + 1 + (int8_t)pc[back + 1];
        else if (nop == OP_goto && back + 4 < len)
            ntgt = back + 1 + (int32_t)whale_get_u32(pc + back + 1);
        else
            return 0;
        if (ntgt != head)
            return 0;
    }
    if (back < 2 || pc[back - 2] != OP_inc_loc)
        return 0;
    g = (int)pc[back - 1];
    if (g < 0 || g >= var_count)
        return 0;
    /* head test is `get_loc g; push K; lt; if_false exit` */
    {
        int gg = -1;

        if (!whale_get_loc_at(pc, len, head, var_count, &gg, &gl) || gg != g)
            return 0;
    }
    {
        int kp = head + gl;

        if (!whale_push_lit(pc, len, kp, &kv, &kl))
            return 0;
        if (kv < 1 || kv > 8 || kv != (double)(int)kv)
            return 0;
    }
    {
        int lp = head + gl + kl;

        if (lp >= len || pc[lp] != OP_lt)
            return 0;
        {
            int ip = lp + 1;

            if (ip >= len)
                return 0;
            ifop = pc[ip];
            if (ifop == OP_if_false8 && ip + 1 < len)
                exitp = ip + 1 + (int8_t)pc[ip + 1];
            else if (ifop == OP_if_false && ip + 4 < len)
                exitp = ip + 1 + (int32_t)whale_get_u32(pc + ip + 1);
            else
                return 0;
            if (exitp < 0 || exitp > len)
                return 0;
        }
    }
    /* `g = 0` right before the head */
    {
        int pp = -1, vp = -1, vl = 0;

        if (head < 2)
            return 0;
        if (pc[head - 1] >= OP_put_loc0 && pc[head - 1] <= OP_put_loc3) {
            vp = pc[head - 1] - OP_put_loc0;
            pp = head - 2;
        } else if (head >= 3 && pc[head - 2] == OP_put_loc8) {
            vp = (int)pc[head - 1];
            pp = head - 3;
        } else {
            return 0;
        }
        if (vp != g)
            return 0;
        if (!whale_push_lit(pc, len, pp, &kv, &vl) || kv != 0)
            return 0;
        (void)cond;
    }
    /* No edge may enter this loop from outside.
       The expander drops `Lhead:` - the body is inlined K times - so a label at
       the head must not be anyone else's destination. The back edge is the one
       legitimate reference and it is at `back`; every other reference to
       `[head, back]` would have to come from outside the loop, because the loop
       above already refused any in-body branch whose target is outside the
       body. Scan the whole function for a branch into the range.
       Same rule as the fused compare+branch (whale_fuse_span_clear): an
       optimisation that consumes an instruction must not consume a label
       somebody else jumps to. */
    {
        int q;

        for (q = 0; q < len; ) {
            int qo = (int)pc[q];
            int qsz = whale_op_size_of(qo);
            int t2 = -1;

            if (qsz <= 0 || q + qsz > len)
                break;
            if (qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) {
                if (q + 1 < len)
                    t2 = q + 1 + (int8_t)pc[q + 1];
            } else if (qo == OP_goto || qo == OP_if_false || qo == OP_if_true) {
                if (q + 4 < len)
                    t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
            }
            if (t2 >= head && t2 <= back && q != back)
                return 0;   /* an edge from outside the loop into it */
            q += qsz;
        }
    }
    /* single incrementing write, no call, no foreign exit inside */
    for (q = head; q <= back; ) {
        int qo = (int)pc[q];
        int w;

        qsz = whale_op_size_of(qo);
        if (qsz <= 0 || q + qsz > len)
            return 0;
        if (qo == OP_goto8 || qo == OP_goto || qo == OP_if_false8 ||
            qo == OP_if_false || qo == OP_if_true8 || qo == OP_if_true) {
            int t2 = -1;

            if ((qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) &&
                q + 1 < len)
                t2 = q + 1 + (int8_t)pc[q + 1];
            else if (q + 4 < len)
                t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
            if (t2 < head || t2 > back) {
                /* leaving the body: only the head test's exit and the back
                   edge's return to head are allowed */
                int is_head_test = (q + qsz == head + gl + kl + 1 + 2) ||
                                   (q + qsz == head + gl + kl + 1 + 5);
                int is_back_edge = (q == back);

                if (!((t2 == exitp && is_head_test) || (t2 == head && is_back_edge)))
                    return 0;
            }
        }
        w = whale_writes_local(qo, pc, q);
        if (w == g) {
            if (q == back - 2)
                writes++;
            else
                return 0;
        }
        q += qsz;
    }
    if (writes != 1)
        return 0;
    {
        int k;

        for (k = 0; k < call_n; k++)
            if (call_pos[k] >= head && call_pos[k] <= back)
                return 0;
    }
    /* nested loops inside are fine to leave looping (only the innermost with
       a proven trip is expanded); but an inner loop head inside would need
       its own buffer handling - the expander only takes a body with no
       inner loop head of its own. */
    {
        int qq;

        for (qq = head + 1; qq <= back; qq++)
            if (loop_back[qq] >= 0)
                return 0;
    }
    *g_out = g;
    *exit_out = exitp;
    {
        double k2 = 0;
        int kl2 = 0;

        if (!whale_push_lit(pc, len, head + gl, &k2, &kl2))
            return 0;
        return (int)k2;
    }
}

/* A `get_loc v` at q whose value feeds a bitwise consumer: a single-operand
   int op on the read itself (`get_loc v; not`), or a binary int op whose right
   operand is built in between (`get_loc v; push K; and`, or the nested
   `get_loc v; get_loc w; push K; shl; xor`, or bitops' `get_loc v; ...;
   add; push K; and`). The walk tracks the operands pushed after the read and
   whether each is int-clean (a literal or a bitwise result); an op reached
   with at most one operand on top consumes the read. `+`/`-` are transparent
   only when the other operand is int-clean: `trunc(x + k) == trunc(x) + k`
   for an integer k, so the fractional part (if any) survives to the bitwise
   consumer and is truncated there exactly like JS. `+ x` with a double x, and
   `*` `/` comparisons, refuse. `>>>` (shr) refuses: it exceeds int32.
   Returns 1 with the consumer opcode in *cop. */
static int whale_int_consumer_at(const uint8_t *pc, int len, int q, int *cop)
{
    uint8_t st[8];
    int depth = 0;
    int k = q + 1;
    int step;

    for (step = 0; step < 8 && k < len; step++) {
        int o = (int)pc[k];
        int s = whale_op_size_of(o);

        if (s <= 0 || k + s > len)
            return 0;
        if (o == OP_and || o == OP_or || o == OP_xor || o == OP_shl ||
            o == OP_sar || o == OP_mod) {
            if (depth <= 1) {
                *cop = o;
                return 1;
            }
            depth--;
            st[depth - 1] = 1;
        } else if (o == OP_not) {
            if (depth == 0) {
                *cop = o;
                return 1;
            }
            st[depth - 1] = 1;
        } else if (o == OP_add || o == OP_sub) {
            if (depth == 0 || !st[depth - 1])
                return 0;
            if (depth == 1) {
                depth = 0;      /* the read is now an int sum */
            } else {
                int both = st[depth - 2];

                depth--;
                st[depth - 1] = (uint8_t)both;
            }
        } else if (whale_fn_arg_push(o)) {
            if (depth >= 8)
                return 0;
            st[depth++] = (o >= OP_push_0 && o <= OP_push_7) ||
                          o == OP_push_minus1 || o == OP_push_i8 ||
                          o == OP_push_i16 || o == OP_push_i32 ||
                          o == OP_push_true || o == OP_push_false;
        } else {
            return 0;
        }
        k += s;
    }
    return 0;
}

/* `get_loc v` at q opening a self-assignment `v = v <op> X` with `+` or `-`,
   where X is int-clean and bounded by WHALE_INT_DRIFT (a literal, `x & m`,
   `x % k`) and the store right after the arithmetic writes v back. Such a read
   never leaves the local as a double: every other read is a bitwise consumer
   (ToInt32) or another self-assignment, and `trunc(x + k) == trunc(x) + k` for
   an integer k, so the double and the int32 mirror agree on the 32 bits every
   consumer sees. The drift bound is what keeps the value inside int32 between
   two bitwise stores - the exit edge boxes the mirror as a plain `(double)`.
   *storep, when given, receives the store's position. */
#define WHALE_INT_DRIFT (1 << 20)
static int whale_int_selfassign_at(const uint8_t *pc, int len, int q, int v,
                                   int *storep)
{
    int64_t lo[8], hi[8];
    int depth = 0;
    int k = q + 1;
    int step;

    for (step = 0; step < 8 && k < len; step++) {
        int o = (int)pc[k];
        int s = whale_op_size_of(o);

        if (s <= 0 || k + s > len)
            return 0;
        if (o == OP_add || o == OP_sub) {
            int sp = k + s;

            if (depth != 1 || sp >= len ||
                whale_store_local(pc, len, sp, 0) != v)
                return 0;
            if (lo[0] < -WHALE_INT_DRIFT || hi[0] > WHALE_INT_DRIFT)
                return 0;
            if (storep)
                *storep = sp;
            return 1;
        }
        if (o == OP_and) {
            if (depth < 2)
                return 0;
            depth--;
            lo[depth - 1] = 0;
            hi[depth - 1] = (hi[depth] >= 0) ? hi[depth] : 2147483647LL;
        } else if (o == OP_mod) {
            if (depth < 2)
                return 0;
            depth--;
            lo[depth - 1] = (hi[depth] > 0) ? -(hi[depth] - 1) : -2147483648LL;
            hi[depth - 1] = (hi[depth] > 0) ? hi[depth] - 1 : 2147483647LL;
        } else if (o == OP_not || o == OP_or || o == OP_xor ||
                   o == OP_shl || o == OP_sar) {
            if (o == OP_not) {
                if (depth < 1)
                    return 0;
            } else {
                if (depth < 2)
                    return 0;
                depth--;
            }
            lo[depth - 1] = -2147483648LL;
            hi[depth - 1] = 2147483647LL;
        } else if (whale_fn_arg_push(o)) {
            double lv = 0;
            int ll = 0;

            if (depth >= 8)
                return 0;
            if (whale_push_lit(pc, len, k, &lv, &ll) &&
                lv >= -2147483648.0 && lv <= 2147483647.0) {
                lo[depth] = hi[depth] = (int64_t)lv;
            } else {
                lo[depth] = -2147483648LL;
                hi[depth] = 2147483647LL;
            }
            depth++;
        } else {
            return 0;
        }
        k += s;
    }
    return 0;
}

/* Is the store at q the tail of `v = v <op> X`? A `+`/`-` producer on a
   store is only int-safe with that evidence: `v = a + b` on two doubles
   stores a fractional value, which the mirror would truncate. The read of v
   is found by scanning forward from the body start, so only real instruction
   starts are considered, and the chain has to end exactly at q. */
static int whale_int_selfassign_store(const uint8_t *pc, int len, int head,
                                      int q, int v)
{
    int p;

    for (p = head; p < q; ) {
        int o = (int)pc[p];
        int s = whale_op_size_of(o);
        int r = -1, st = -1;

        if (s <= 0 || p + s > len)
            return 0;
        if (o >= OP_get_loc0 && o <= OP_get_loc3)
            r = o - OP_get_loc0;
        else if (o == OP_get_loc8 && p + 1 < len)
            r = (int)pc[p + 1];
        else if (o == OP_get_loc && p + 2 < len)
            r = (int)whale_get_u16(pc + p + 1);
        if (r == v && whale_int_selfassign_at(pc, len, p, v, &st) && st == q)
            return 1;
        p += s;
    }
    return 0;
}

/* Does local v enter the loop holding an integer? The mirror starts as
   `I<v> = (int)L<v>`, so a fractional initialiser (`var acc = 0.5`) would run
   the loop from 0 while the double path keeps the fraction - and with a
   `+`/`-` self-assignment nothing ever truncates it back. The last store to v
   before the head has to be a put of an int32 literal; anything else (a
   constant-pool double, an argument, a call result) refuses the mirror. */
static int whale_int_entry_int(const uint8_t *pc, int len, int head, int v)
{
    int p = 0, prev = -1, found = 0;

    while (p < head) {
        int o = (int)pc[p];
        int s = whale_op_size_of(o);

        if (s <= 0 || p + s > head)
            return 0;
        if (whale_store_local(pc, len, p, s) == v) {
            found = 1;
            if (prev < 0)
                return 0;
            {
                double lv = 0;
                int ll = 0;

                if (!whale_push_lit(pc, len, prev, &lv, &ll))
                    return 0;
                if (lv < -2147483648.0 || lv > 2147483647.0 ||
                    lv != (double)(int)lv)
                    return 0;
            }
        }
        prev = p;
        p += s;
    }
    return found;
}

/* The int literal instruction ending exactly at `end`, value in *out.
   Instruction starts are found by walking from `from`, so a byte inside a
   literal cannot be mistaken for the start of one. push_i32 is included here
   (whale_push_lit deliberately is not): `x & 0xffff` and `x % 7` both push
   their mask through it. */
static int whale_int_lit_ending_at(const uint8_t *pc, int len, int from, int end,
                                   double *out)
{
    int p;

    for (p = from; p < end; ) {
        int o = (int)pc[p];
        int s = whale_op_size_of(o);
        int ln = 0;

        if (s <= 0 || p + s > len)
            return 0;
        if (p + s == end) {
            if (o == OP_push_i32 && p + 4 < len) {
                *out = (double)(int32_t)whale_get_u32(pc + p + 1);
                return 1;
            }
            return whale_push_lit(pc, len, p, out, &ln);
        }
        p += s;
    }
    return 0;
}

/* Was the value local v holds just before q already bounded well inside int32?
   A `+`/`-` self-assignment drifts it by at most WHALE_INT_DRIFT, so the mirror
   stays in int32 as long as the last store to v in this iteration was
   `x & M` or `x % M` with 0 < M <= 2^30. Without that, `acc = acc + 1` from
   2^31-1 would wrap in the mirror while the double keeps growing, and the exit
   edge's `(double)I<v>` would box the wrong number. Any other store to v in
   between (a multi-byte put, a bitwise result - which can sit at 2^31-1 -
   add_loc, another self-assignment) clears the proof. */
static int whale_int_bounded_before(const uint8_t *pc, int len, int head,
                                    int q, int v)
{
    int p, bounded = 0;
    double mv = 0;

    for (p = head; p < q; ) {
        int o = (int)pc[p];
        int s = whale_op_size_of(o);

        if (s <= 0 || p + s > len)
            return 0;
        if (whale_store_local(pc, len, p, s) == v) {
            int po = (s == 1 && p > head) ? (int)pc[p - 1] : -1;

            if ((po == OP_and || po == OP_mod) &&
                whale_int_lit_ending_at(pc, len, head, p - 1, &mv) &&
                mv > 0 && mv <= 1073741824.0)
                bounded = 1;
            else
                bounded = 0;
        }
        p += s;
    }
    return bounded;
}

/* Recognise `for (g = 0; g < K; g++) <int-pure body>` at [head, back] and
   fill the int-region descriptor: the induction local plus every `put_loc v`
   produced by an int bitwise op and consumed only by bitwise triples (see
   whale_int_consumer_at). `set_loc`/`add_loc` writes to a candidate refuse
   (set leaves a double-meaning value on the stack); `+ - * /`, comparisons
   consuming a candidate refuse (they need doubles); `>>>` refuses (exceeds
   int32). The bound is a small literal (<= 2^30, no overflow possible) or a
   parameter (need_guard = 1). Every rejection is conservative. */
static int whale_loop_int_of(const uint8_t *pc, int len, int head, int back,
                             int var_count, const int *loop_back,
                             const int *call_pos, int call_n,
                             WhaleIntLoop *out)
{
    int g = -1, gl = 0, kl = 0, ifop, exitp = -1;
    double kv = 0;
    int q, qsz;
    int put_prod[WHALE_JIT_MAX_SLOTS];
    int put_cnt[WHALE_JIT_MAX_SLOTS];
    int no_mirror[WHALE_JIT_MAX_SLOTS];
    int i;

    if (head < 0 || back <= head || back >= len)
        return 0;
    /* back edge is `...; inc_loc g; goto head` */
    {
        int nop = pc[back], ntgt = -1;

        if (nop == OP_goto8 && back + 1 < len)
            ntgt = back + 1 + (int8_t)pc[back + 1];
        else if (nop == OP_goto && back + 4 < len)
            ntgt = back + 1 + (int32_t)whale_get_u32(pc + back + 1);
        else
            return 0;
        if (ntgt != head)
            return 0;
    }
    if (back < 2 || pc[back - 2] != OP_inc_loc)
        return 0;
    g = (int)pc[back - 1];
    if (g < 0 || g >= var_count || g >= WHALE_JIT_MAX_SLOTS)
        return 0;
    /* head test is `get_loc g; X; lt; if_false exit` (`<` only) */
    {
        int gg = -1;

        if (!whale_get_loc_at(pc, len, head, var_count, &gg, &gl) || gg != g)
            return 0;
    }
    {
        int kp = head + gl;
        int op;

        if (whale_push_lit(pc, len, kp, &kv, &kl)) {
            if (kv < 1 || kv > 1073741824.0 || kv != (double)(int)kv)
                return 0;
            out->k_is_arg = 0;
            out->k = kv;
            out->need_guard = 0;
        } else {
            op = (kp < len) ? pc[kp] : -1;
            if (op >= OP_get_arg0 && op < OP_get_arg0 + 4) {
                out->k_is_arg = 1;
                out->k_arg = op - OP_get_arg0;
                kl = 1;
            } else if (op == OP_get_arg && kp + 2 < len) {
                out->k_is_arg = 1;
                out->k_arg = (int)whale_get_u16(pc + kp + 1);
                kl = 3;
            } else {
                return 0;
            }
            /* The bound is read as the double A<k_arg>, which only exists for
               an argument that does not travel in an object slot. */
            if (whale_arg_in_slot(out->k_arg))
                return 0;
            out->k = 0;
            out->need_guard = 1;
        }
    }
    {
        int lp = head + gl + kl;

        if (lp >= len || pc[lp] != OP_lt)
            return 0;
        {
            int ip = lp + 1;

            if (ip >= len)
                return 0;
            ifop = pc[ip];
            if (ifop == OP_if_false8 && ip + 1 < len)
                exitp = ip + 1 + (int8_t)pc[ip + 1];
            else if (ifop == OP_if_false && ip + 4 < len)
                exitp = ip + 1 + (int32_t)whale_get_u32(pc + ip + 1);
            else
                return 0;
            if (exitp < 0 || exitp > len)
                return 0;
            /* the exit leaves the loop body */
            if (exitp >= head && exitp <= back)
                return 0;
        }
    }
    /* `g = 0` right before the head */
    {
        int pp = -1, vp = -1, vl = 0;
        double zv = 0;

        if (head < 2)
            return 0;
        if (pc[head - 1] >= OP_put_loc0 && pc[head - 1] <= OP_put_loc3) {
            vp = pc[head - 1] - OP_put_loc0;
            pp = head - 2;
        } else if (head >= 3 && pc[head - 2] == OP_put_loc8) {
            vp = (int)pc[head - 1];
            pp = head - 3;
        } else {
            return 0;
        }
        if (vp != g)
            return 0;
        if (!whale_push_lit(pc, len, pp, &zv, &vl) || zv != 0)
            return 0;
    }
    for (i = 0; i < WHALE_JIT_MAX_SLOTS; i++) {
        put_prod[i] = -1;
        put_cnt[i] = 0;
        no_mirror[i] = 0;
    }
    /* body scan: no call, no foreign exit, no inner head; g written only at
       back-2; record each put_loc's producer (the opcode right before it). */
    for (q = head; q <= back; ) {
        int qo = (int)pc[q];
        int w;

        qsz = whale_op_size_of(qo);
        if (qsz <= 0 || q + qsz > len)
            return 0;
        if (qo == OP_goto8 || qo == OP_goto || qo == OP_if_false8 ||
            qo == OP_if_false || qo == OP_if_true8 || qo == OP_if_true) {
            int t2 = -1;

            if ((qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) &&
                q + 1 < len)
                t2 = q + 1 + (int8_t)pc[q + 1];
            else if (q + 4 < len)
                t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
            if (t2 < head || t2 > back) {
                int is_head_test = (q == head + gl + kl + 1);
                int is_back_edge = (q == back);

                if (!((t2 == exitp && is_head_test) || (t2 == head && is_back_edge)))
                    return 0;
            }
        }
        w = whale_writes_local(qo, pc, q);
        if (w == g) {
            if (q == back - 2)
                ; /* the induction increment */
            else
                return 0;
        } else if (w >= 0) {
            /* Producer = opcode ending right at q (the value on top). Only
               single-byte stores can read it off at q-1: a put_loc8's q-1 is
               its own slot operand, not the producer. Multi-byte stores keep
               -2 (double path, always safe).

               set_loc leaves a double-meaning value on the stack, so it is
               only int-safe when the next consumer turns it back into an int
               (bitwise triple) or when it is folded straight back into the
               same local (`v = v - X`). add_loc/inc/dec/check stores
               read-modify-write a double and always blacklist. Only g must
               have the single induction write. */
            int po = -2;

            if (w >= WHALE_JIT_MAX_SLOTS)
                return 0;
            /* single-byte stores read the producer at q-1; a multi-byte
               store's q-1 is its own slot operand. */
            if (((qo >= OP_put_loc0 && qo <= OP_put_loc3) ||
                 (qo >= OP_set_loc0 && qo <= OP_set_loc3)) && q > head)
                po = (int)pc[q - 1];
            {
                int is_int = (po == OP_and || po == OP_or || po == OP_xor ||
                              po == OP_shl || po == OP_sar || po == OP_not);

                /* `+`/`-` producers are int only with all three proofs: the
                   store closes `v = v <op> X` with an int X (see
                   whale_int_selfassign_store), v enters the loop holding an
                   integer (whale_int_entry_int), and the value was already
                   masked into int32 earlier in the same iteration
                   (whale_int_bounded_before) - otherwise the mirror could
                   wrap where the double grows. */
                if (!is_int && (po == OP_add || po == OP_sub))
                    is_int = whale_int_selfassign_store(pc, len, head, q, w) &&
                             whale_int_entry_int(pc, len, head, w) &&
                             whale_int_bounded_before(pc, len, head, q, w);
                if (qo == OP_put_loc || qo == OP_put_loc8 ||
                    (qo >= OP_put_loc0 && qo <= OP_put_loc3)) {
                    put_cnt[w]++;
                    if (!is_int)
                        put_prod[w] = -2; /* non-int producer */
                    else if (put_prod[w] == -1)
                        put_prod[w] = po;
                    else if (put_prod[w] != -2)
                        put_prod[w] = -3; /* every producer seen is int */
                } else if (qo >= OP_set_loc0 && qo <= OP_set_loc3) {
                    /* set_loc leaves the value on the stack, so it is int-safe
                       only when the next consumer turns it back into an int
                       (bitwise triple) or when it is folded straight back
                       into the same local. */
                    int cop = -1;

                    if (is_int &&
                        (whale_int_consumer_at(pc, len, q, &cop) ||
                         whale_int_selfassign_at(pc, len, q, w, NULL))) {
                        put_cnt[w]++;
                        if (put_prod[w] == -1)
                            put_prod[w] = po;
                        else if (put_prod[w] != -2)
                            put_prod[w] = -3;
                    } else {
                        no_mirror[w] = 1;
                    }
                } else {
                    no_mirror[w] = 1;
                }
            }
        }
        q += qsz;
    }
    {
        int k;

        for (k = 0; k < call_n; k++)
            if (call_pos[k] >= head && call_pos[k] <= back)
                return 0;
    }
    {
        int qq;

        for (qq = head + 1; qq <= back; qq++)
            if (loop_back[qq] >= 0)
                return 0;
    }
    /* mirror set: g plus puts produced by int bitwise ops. `mod` is not a
       producer (its emitter may keep fmod on the cold branch - a double),
       but it is a consumer (its fast path takes ints). */
    out->mirror[g] = 1;
    /* g's own reads must also be int-clean: the head test's `get_loc g` is
       the bound compare (exempt - `I<g> < X` promotes exactly like JS), but
       any other read next to a `+` or comparison refuses the whole loop. */
    {
        int qq2, ok = 1;

        for (qq2 = head; qq2 <= back && ok; ) {
            int qo2 = (int)pc[qq2];
            int qsz2 = whale_op_size_of(qo2);
            int r = -1, cop = -1;

            if (qsz2 <= 0 || qq2 + qsz2 > len) {
                ok = 0;
                break;
            }
            if (qo2 >= OP_get_loc0 && qo2 <= OP_get_loc3)
                r = qo2 - OP_get_loc0;
            else if (qo2 == OP_get_loc8 && qq2 + 1 < len)
                r = (int)pc[qq2 + 1];
            else if (qo2 == OP_get_loc && qq2 + 2 < len)
                r = (int)whale_get_u16(pc + qq2 + 1);
            if (r == g && qq2 != head) {
                if (!whale_int_consumer_at(pc, len, qq2, &cop))
                    return 0;
            }
            qq2 += qsz2;
        }
    }
    for (i = 0; i < var_count && i < WHALE_JIT_MAX_SLOTS; i++) {
        int po;

        if (i == g || put_cnt[i] == 0 || no_mirror[i])
            continue;
        po = put_prod[i];
        if (po != -3 && po != OP_and && po != OP_or && po != OP_xor &&
            po != OP_shl && po != OP_sar && po != OP_not)
            continue;
        /* every read of i inside the body must sit next to a bitwise
           consumer (triple check) or fold straight back into i (`i = i - X`);
           a `+` or comparison load refuses. */
        {
            int qq2, ok = 1;

            for (qq2 = head; qq2 <= back && ok; ) {
                int qo2 = (int)pc[qq2];
                int qsz2 = whale_op_size_of(qo2);
                int r = -1, cop = -1;

                if (qsz2 <= 0 || qq2 + qsz2 > len) {
                    ok = 0;
                    break;
                }
                if (qo2 >= OP_get_loc0 && qo2 <= OP_get_loc3)
                    r = qo2 - OP_get_loc0;
                else if (qo2 == OP_get_loc8 && qq2 + 1 < len)
                    r = (int)pc[qq2 + 1];
                else if (qo2 == OP_get_loc && qq2 + 2 < len)
                    r = (int)whale_get_u16(pc + qq2 + 1);
                if (r == i) {
                    /* the head test's own `get_loc g` is the bound compare,
                       not a bitwise consumer - g is exempt, candidates are
                       never read there (their store comes later anyway). */
                    if (!whale_int_consumer_at(pc, len, qq2, &cop) &&
                        !whale_int_selfassign_at(pc, len, qq2, i, NULL))
                        ok = 0;
                }
                qq2 += qsz2;
            }
            if (!ok)
                continue;
        }
        out->mirror[i] = 1;
    }
    out->ok = 1;
    out->g = g;
    out->exitp = exitp;
    return 1;
}

/* Recognise `for (g = C0; g <= K; g++) if (arr[g]) acc++` at [head, back].
   The body must be exactly: the bound test, one `arr[g]` read
   (`get_loc arr; get_loc g; get_array_el` adjacent - reads have no
   stack-shuffling prologue, unlike stores), one `if_false` skipping the
   increment, one `inc_loc acc`, the induction increment, and the back edge.
   acc must differ from g. Everything else refuses. */
static int whale_loop_count_of(const uint8_t *pc, int len, int head, int back,
                               int var_count, const int *loop_back,
                               const int *call_pos, int call_n,
                               WhaleCountLoop *out)
{
    int g = -1, gl = 0, kl = 0, ip = -1, ifop = -1, exitp = -1, le = -1;
    double kv = 0, c0v = 0;
    int q, qsz, writes = 0, gets = 0, ifs = 0, incs = 0, acc = -1;
    int body;

    if (head < 0 || back <= head || back >= len)
        return 0;
    {
        int nop = pc[back], ntgt = -1;

        if (nop == OP_goto8 && back + 1 < len)
            ntgt = back + 1 + (int8_t)pc[back + 1];
        else if (nop == OP_goto && back + 4 < len)
            ntgt = back + 1 + (int32_t)whale_get_u32(pc + back + 1);
        else
            return 0;
        if (ntgt != head)
            return 0;
    }
    if (back < 2 || pc[back - 2] != OP_inc_loc)
        return 0;
    g = (int)pc[back - 1];
    if (g < 0 || g >= var_count)
        return 0;
    {
        int gg = -1;

        if (!whale_get_loc_at(pc, len, head, var_count, &gg, &gl) || gg != g)
            return 0;
    }
    {
        int kp = head + gl;

        if (whale_push_lit(pc, len, kp, &kv, &kl)) {
            if (kv < 1 || kv > 2147483647.0 || kv != (double)(int)kv)
                return 0;
            out->k_is_arg = 0;
            out->k = kv;
        } else {
            int op = (kp < len) ? pc[kp] : -1;

            if (op >= OP_get_arg0 && op < OP_get_arg0 + 4) {
                out->k_is_arg = 1;
                out->k_arg = op - OP_get_arg0;
                kl = 1;
            } else if (op == OP_get_arg && kp + 2 < len) {
                out->k_is_arg = 1;
                out->k_arg = (int)whale_get_u16(pc + kp + 1);
                kl = 3;
            } else {
                return 0;
            }
            if (whale_arg_in_slot(out->k_arg))
                return 0;
            out->k = 0;
        }
    }
    {
        int lp = head + gl + kl;

        if (lp >= len)
            return 0;
        if (pc[lp] == OP_lt)
            le = 0;
        else if (pc[lp] == OP_lte)
            le = 1;
        else
            return 0;
        ip = lp + 1;
        if (ip >= len)
            return 0;
        ifop = pc[ip];
        if (ifop == OP_if_false8 && ip + 1 < len)
            exitp = ip + 1 + (int8_t)pc[ip + 1];
        else if (ifop == OP_if_false && ip + 4 < len)
            exitp = ip + 1 + (int32_t)whale_get_u32(pc + ip + 1);
        else
            return 0;
        if (exitp < 0 || exitp > len)
            return 0;
    }
    {
        int vp = -1, vl = 0, pp = -1;

        if (head < 2)
            return 0;
        if (pc[head - 1] >= OP_put_loc0 && pc[head - 1] <= OP_put_loc3) {
            vp = pc[head - 1] - OP_put_loc0;
            pp = head - 2;
        } else if (head >= 3 && pc[head - 2] == OP_put_loc8) {
            vp = (int)pc[head - 1];
            pp = head - 3;
        } else {
            return 0;
        }
        if (vp != g)
            return 0;
        if (!whale_push_lit(pc, len, pp, &c0v, &vl) || c0v < 0 ||
            c0v > 2147483647.0 || c0v != (double)(int)c0v)
            return 0;
        if (!out->k_is_arg && (le ? c0v > kv : c0v >= kv))
            return 0;
    }
    body = ip + (ifop == OP_if_false8 ? 2 : 5);
    for (q = body; q <= back; ) {
        int qo = (int)pc[q];

        qsz = whale_op_size_of(qo);
        if (qsz <= 0 || q + qsz > len)
            return 0;
        if (qo == OP_goto8 || qo == OP_goto || qo == OP_if_false8 ||
            qo == OP_if_false || qo == OP_if_true8 || qo == OP_if_true) {
            int t2 = -1;

            if ((qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) &&
                q + 1 < len)
                t2 = q + 1 + (int8_t)pc[q + 1];
            else if (q + 4 < len)
                t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
            if (t2 < head || t2 > back) {
                int is_back_edge = (q == back);

                if (!(t2 == head && is_back_edge))
                    return 0;
            } else {
                /* inner join (the increment skip): must stay inside */
                ifs++;
            }
            q += qsz;
            continue;
        }
        if (qo == OP_get_array_el) {
            /* `arr[g]` read: `get_loc arr; get_loc g` immediately before.
               Reads have no shuffling prologue, so adjacency holds: try the
               three possible load lengths backwards for both. */
            int g2 = -1, gl2 = 0, found = 0, off;

            if (gets != 0)
                return 0;
            for (off = 1; off <= 3 && !found; off++) {
                int s = q - off;

                if (s >= body &&
                    whale_get_loc_at(pc, len, s, var_count, &g2, &gl2) &&
                    s + gl2 == q && g2 == g) {
                    int a2 = -1, al2 = 0, foff, ok = 0;

                    for (foff = 1; foff <= 3; foff++) {
                        int cs = s - foff;

                        if (cs >= body &&
                            whale_get_loc_at(pc, len, cs, var_count, &a2,
                                             &al2) &&
                            cs + al2 == s) {
                            ok = 1;
                            break;
                        }
                        a2 = -1;
                    }
                    if (ok)
                        found = 1;
                    else
                        g2 = -1;
                } else {
                    g2 = -1;
                }
            }
            if (!found)
                return 0;
            gets++;
            q += qsz;
            continue;
        }
        if (qo == OP_inc_loc) {
            int w = (int)pc[q + 1];

            if (q == back - 2) {
                if (w != g)
                    return 0;
                writes++;
            } else {
                if (w == g)
                    return 0;
                if (incs != 0)
                    return 0;
                acc = w;
                incs++;
            }
            q += qsz;
            continue;
        }
        {
            int w = whale_writes_local(qo, pc, q);

            if (w == g)
                return 0;
            if (w >= 0)
                return 0;
        }
        /* the single element read is allowed through (its TAU8 identity is
           confirmed from the body tokens at loop_end, like the memset
           store); everything else must be pure */
        if (qo != OP_get_array_el && !whale_is_pure_num_op(qo))
            return 0;
        q += qsz;
    }
    if (writes != 1 || gets != 1 || incs != 1 || ifs < 1)
        return 0;
    if (acc < 0 || acc >= var_count || acc == g)
        return 0;
    {
        int k;

        for (k = 0; k < call_n; k++)
            if (call_pos[k] >= head && call_pos[k] <= back)
                return 0;
    }
    {
        int qq;

        for (qq = head + 1; qq <= back; qq++)
            if (loop_back[qq] >= 0)
                return 0;
    }
    out->g = g;
    out->acc = acc;
    out->c0 = c0v;
    out->le = le;
    out->exitp = exitp;
    out->ok = 1;
    return 1;
}

/* Recognise a reusable in-loop build at [head, back]: exactly one OP_object,
   then only numeric define_field/put_field/get_field (values, never new
   identities), exactly one put_array_el parking the object, the induction
   increment, and the back edge. No call in the body, no inner head. The
   parked array's local is recorded for the caller-side write-only proof
   (no get_array_el/get_length on it anywhere in the function, no return or
   global/closure store of it or the object - checked by the caller, which
   sees the whole body; here only the local number is reported).
   Every rejection is conservative. */
static int whale_loop_reuse_of(const uint8_t *pc, int len, int head, int back,
                               int var_count, const int *loop_back,
                               const int *call_pos, int call_n,
                               int *objpos_out, int *arrpos_out)
{
    int q, qsz;
    int objpos = -1, arrpos = -1;
    int exitp = -1;
    int nop = -1, ntgt = -1;

    if (head < 0 || back <= head || back >= len)
        return 0;
    nop = pc[back];
    if (nop == OP_goto8 && back + 1 < len)
        ntgt = back + 1 + (int8_t)pc[back + 1];
    else if (nop == OP_goto && back + 4 < len)
        ntgt = back + 1 + (int32_t)whale_get_u32(pc + back + 1);
    else
        return 0;
    if (ntgt != head)
        return 0;
    for (q = head; q <= back; ) {
        int qo = (int)pc[q];

        qsz = whale_op_size_of(qo);
        if (qsz <= 0 || q + qsz > len)
            return 0;
        if (qo == OP_goto8 || qo == OP_goto || qo == OP_if_false8 ||
            qo == OP_if_false || qo == OP_if_true8 || qo == OP_if_true) {
            int t2 = -1;

            if ((qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) &&
                q + 1 < len)
                t2 = q + 1 + (int8_t)pc[q + 1];
            else if (q + 4 < len)
                t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
            /* leaving the body: the back edge home, plus one exit (the head
               test's) - anything else refuses. */
            if (t2 < head || t2 > back) {
                if (t2 == head && q == back) {
                    q += qsz;
                    continue;
                }
                if (exitp < 0) {
                    exitp = t2;
                    q += qsz;
                    continue;
                }
                return 0;
            }
            q += qsz;
            continue;
        }
        if (qo == OP_object) {
            if (objpos >= 0)
                return 0;
            objpos = q;
            q += qsz;
            continue;
        }
        if (qo == OP_put_array_el) {
            if (arrpos >= 0)
                return 0;
            arrpos = q;
            q += qsz;
            continue;
        }
        /* numeric field init/update/read: values only, no new identity. */
        if (qo == OP_define_field || qo == OP_put_field ||
            qo == OP_get_field || qo == OP_get_field2) {
            q += qsz;
            continue;
        }
        /* the parked array's local read (its reference for the store) and
           any other local traffic: induction, accumulators and pure numerics
           all pass the generic gate below (they are pure-num ops), so no
           special record is needed here. */
        switch (qo) {
        case OP_swap: case OP_dup: case OP_nip: case OP_nip1:
        case OP_drop: case OP_to_propkey: case OP_to_propkey2:
        case OP_is_undefined_or_null:
            break;
        default:
            if (!whale_is_pure_num_op(qo))
                return 0;
            break;
        }
        q += qsz;
    }
    if (objpos < 0 || arrpos < 0)
        return 0;
    {
        int k;

        for (k = 0; k < call_n; k++)
            if (call_pos[k] >= head && call_pos[k] <= back)
                return 0;
    }
    {
        int qq;

        for (qq = head + 1; qq <= back; qq++)
            if (loop_back[qq] >= 0)
                return 0;
    }
    *objpos_out = objpos;
    *arrpos_out = arrpos;
    return 1;
}

/* Write-only/escape proof for a reuse candidate: the parked array (found via
   the put_array_el at arrpos: `get_loc arr` just before its index sequence)
   must never be read in this function (no get_array_el/get_length on it),
   never returned, never stored global/closure, and the function must contain
   no call at all (a call could stash either object anywhere) and no return
   of a non-trivial value (only a constant/local-number return proves the
   objects stay local). Conservative on every doubt: an unprovable function
   simply keeps per-trip allocation. */
static int whale_loop_reuse_writeonly(const uint8_t *pc, int len, int head,
                                      int back, int var_count,
                                      int objpos, int arrpos,
                                      int arg_count,
                                      const uint8_t *args_obj,
                                      const uint8_t *args_arr,
                                      const uint8_t *loc_obj)
{
    int q, qsz;
    int arrloc = -1;

    (void)head;
    (void)back;
    /* the parked array's local: the `array_from` + `put_loc arr` pair that
       built it (function-wide; the put closest after the array_from). The
       put_array_el back-scan cannot tell the array operand from the index
       and value operands (all three are get_loc-shaped), so the creation
       pair - not proximity - names the array. */
    {
        int s, found = 0;

        for (s = 0; s < len; s++) {
            int op = (int)pc[s];

            if (op == OP_array_from) {
                int t = s + (int)whale_op_size_of(op);

                if (t < len) {
                    int nop = (int)pc[t];

                    if (nop >= OP_put_loc0 && nop <= OP_put_loc3) {
                        arrloc = nop - OP_put_loc0;
                        found = 1;
                        break;
                    } else if (nop == OP_put_loc8 && t + 1 < len) {
                        arrloc = (int)pc[t + 1];
                        found = 1;
                        break;
                    } else if (nop == OP_put_loc && t + 2 < len) {
                        arrloc = (int)whale_get_u16(pc + t + 1);
                        found = 1;
                        break;
                    }
                }
            }
        }
        if (!found)
            return 0;
        if (arrloc < 0 || arrloc >= var_count)
            return 0;
    }
    for (q = 0; q < len; ) {
        int qo = (int)pc[q];

        qsz = whale_op_size_of(qo);
        if (qsz <= 0 || q + qsz > len)
            return 0;
        /* any call anywhere refuses (could stash either object). */
        if (qo == OP_call || (qo >= OP_call0 && qo <= OP_call3))
            return 0;
        /* array reads of our array refuse (write-only proof). A get_array_el
           or get_length whose receiver is `get_loc arrloc` refuses; other
           receivers are other arrays and fine. */
        if (qo == OP_get_array_el || qo == OP_get_length) {
            int s, hit = 0;

            for (s = q - 1; s >= 0 && s >= q - 6; s--) {
                int op = (int)pc[s];
                int li = -1;

                if (op >= OP_get_loc0 && op <= OP_get_loc3)
                    li = op - OP_get_loc0;
                else if (op == OP_get_loc8 && s + 1 < len)
                    li = (int)pc[s + 1];
                else if (op == OP_get_loc && s + 2 < len)
                    li = (int)whale_get_u16(pc + s + 1);
                else
                    continue;
                if (li == arrloc) {
                    hit = 1;
                    break;
                }
                break;
            }
            if (hit)
                return 0;
        }
        /* global/closure stores refuse (escape). NB: OP_scope_put_var_init
           shares its number (194) with OP_push_i8 by the short/temp overlap
           design, so it is NOT listed (it would veto every small-int push).
           Scoped stores are still covered: any with-block opcode in the
           function refuses below (with can observe any scope). */
        if (qo == OP_put_var || qo == OP_put_var_init ||
            qo == OP_put_var_ref ||
            (qo >= OP_put_var_ref0 && qo <= OP_put_var_ref3) ||
            qo == OP_put_var_ref_check || qo == OP_put_var_ref_check_init ||
            qo == OP_scope_put_var ||
            qo == OP_with_put_var)
            return 0;
        if (qo == OP_with_get_var || qo == OP_with_delete_var ||
            qo == OP_with_make_ref || qo == OP_with_get_ref ||
            qo == OP_with_get_ref_undef)
            return 0;
        /* return of anything but a constant, a plain numeric local or an
           argument never used as an object/array refuses (the parked objects
           must not leave). A bare `return;` (return_undef) is empty. */
        if (qo == OP_return_undef) {
            q += qsz;
            continue;
        }
        if (qo == OP_return) {
            int pp = q - 1;

            if (pp < 0)
                return 0;
            {
                int pop = (int)pc[pp];
                int ai = -1;

                if ((pop >= OP_get_arg0 && pop < OP_get_arg0 + 4))
                    ai = pop - OP_get_arg0;
                else if (pop == OP_get_arg && pp + 2 < len)
                    ai = (int)whale_get_u16(pc + pp + 1);
                if (ai >= 0) {
                    /* an argument: safe unless it ever served as an object
                       or array (then it could smuggle either out). */
                    if (ai >= arg_count || !args_obj || !args_arr)
                        return 0;
                    if (args_obj[ai] || args_arr[ai])
                        return 0;
                } else if ((pop >= OP_get_loc0 && pop <= OP_get_loc3) ||
                           pop == OP_get_loc8 || pop == OP_get_loc) {
                    /* a local: safe unless it holds an object (locals unify
                       objects to slots; a plain numeric local cannot smuggle
                       the parked identities out). */
                    int li = (pop >= OP_get_loc0 && pop <= OP_get_loc3)
                        ? pop - OP_get_loc0
                        : (pop == OP_get_loc8 && pp + 1 < len)
                        ? (int)pc[pp + 1]
                        : (pop == OP_get_loc && pp + 2 < len)
                        ? (int)whale_get_u16(pc + pp + 1) : -1;

                    if (li < 0 || li >= WHALE_JIT_MAX_SLOTS)
                        return 0;
                    if (loc_obj && loc_obj[li])
                        return 0;
                } else if (!((pop >= OP_push_0 && pop <= OP_push_7) ||
                      pop == OP_push_i8 || pop == OP_push_i16 ||
                      pop == OP_push_i32 || pop == OP_push_const ||
                      pop == OP_push_const8 ||
                      pop == OP_add || pop == OP_sub || pop == OP_mul ||
                      pop == OP_div || pop == OP_mod ||
                      pop == OP_and || pop == OP_or || pop == OP_xor ||
                      pop == OP_shl || pop == OP_shr || pop == OP_sar ||
                      pop == OP_neg || pop == OP_plus ||
                      pop == OP_inc || pop == OP_dec ||
                      pop == OP_not || pop == OP_lnot ||
                      pop == OP_lt || pop == OP_lte || pop == OP_gt ||
                      pop == OP_gte || pop == OP_eq || pop == OP_neq ||
                      pop == OP_strict_eq || pop == OP_strict_neq ||
                      pop == OP_is_undefined_or_null))
                    return 0;
            }
        }
        q += qsz;
    }
    /* the built object itself never leaves through a local: it has none (it
       stays on the stack from OP_object to put_array_el - any put_loc of an
       object in between would be a second identity, and the recogniser only
       allows the shape above where the stack object flows straight through).
       Silence unused warnings for the anchor positions. */
    (void)objpos;
    (void)arrpos;
    return 1;
}

/* Recognise `for (g = C0; g <= K / g < K; g++) arr[g] = C` at [head, back].
   The body must contain nothing but the induction increment, the bound test,
   and one `arr[g] = C` store (loads/pushes feeding exactly that, plus the
   back-edge goto). C must be a 0..255 integer (a byte store); the bound must
   keep the trip under 2^31 (memset takes a size_t, but a huge trip is a
   deopt-guard away from being wrong - refuse it here instead). Like the trip
   recogniser, every rejection is conservative. */
static int whale_loop_memset_of(const uint8_t *pc, int len, int head, int back,
                                int var_count, const int *loop_back,
                                const int *call_pos, int call_n,
                                WhaleMemsetLoop *out)
{
    int g = -1, gl = 0, kl = 0, ip = -1, ifop = -1, exitp = -1, le = -1;
    double kv = 0, c0v = 0, cv = 0;
    int q, qsz, writes = 0, puts = 0;

    if (head < 0 || back <= head || back >= len)
        return 0;
    /* back edge is `...; inc_loc g; goto head` with the goto at `back` */
    {
        int nop = pc[back], ntgt = -1;

        if (nop == OP_goto8 && back + 1 < len)
            ntgt = back + 1 + (int8_t)pc[back + 1];
        else if (nop == OP_goto && back + 4 < len)
            ntgt = back + 1 + (int32_t)whale_get_u32(pc + back + 1);
        else
            return 0;
        if (ntgt != head)
            return 0;
    }
    if (back < 2 || pc[back - 2] != OP_inc_loc)
        return 0;
    g = (int)pc[back - 1];
    if (g < 0 || g >= var_count)
        return 0;
    /* head test is `get_loc g; (push K | get_arg K); (lt|lte); if_false exit`.
       The bound may be a literal or a parameter (sieve bounds by `n`). */
    {
        int gg = -1;

        if (!whale_get_loc_at(pc, len, head, var_count, &gg, &gl) || gg != g)
            return 0;
    }
    {
        int kp = head + gl;
        int ka = -1, kal = 0;

        if (whale_push_lit(pc, len, kp, &kv, &kl)) {
            if (kv < 1 || kv > 2147483647.0 || kv != (double)(int)kv)
                return 0;
            out->k_is_arg = 0;
            out->k = kv;
        } else {
            int op = (kp < len) ? pc[kp] : -1;

            if (op >= OP_get_arg0 && op < OP_get_arg0 + 4) {
                ka = op - OP_get_arg0;
                kal = 1;
            } else if (op == OP_get_arg && kp + 2 < len) {
                ka = (int)whale_get_u16(pc + kp + 1);
                kal = 3;
            } else {
                return 0;
            }
            if (whale_arg_in_slot(ka))
                return 0;
            out->k_is_arg = 1;
            out->k_arg = ka;
            out->k = 0;
            kl = kal;
        }
    }
    {
        int lp = head + gl + kl;

        if (lp >= len)
            return 0;
        if (pc[lp] == OP_lt)
            le = 0;
        else if (pc[lp] == OP_lte)
            le = 1;
        else
            return 0;
        ip = lp + 1;
        if (ip >= len)
            return 0;
        ifop = pc[ip];
        if (ifop == OP_if_false8 && ip + 1 < len)
            exitp = ip + 1 + (int8_t)pc[ip + 1];
        else if (ifop == OP_if_false && ip + 4 < len)
            exitp = ip + 1 + (int32_t)whale_get_u32(pc + ip + 1);
        else
            return 0;
        if (exitp < 0 || exitp > len)
            return 0;
    }
    /* `g = C0` right before the head */
    {
        int vp = -1, vl = 0;

        if (head < 2)
            return 0;
        if (pc[head - 1] >= OP_put_loc0 && pc[head - 1] <= OP_put_loc3)
            vp = pc[head - 1] - OP_put_loc0;
        else if (pc[head - 1] == OP_put_loc8 && head < len)
            vp = (int)pc[head];
        else
            return 0;
        if (vp != g)
            return 0;
        if (!whale_push_lit(pc, len, head - 2, &c0v, &vl) || c0v < 0 ||
            c0v > 2147483647.0 || c0v != (double)(int)c0v)
            return 0;
        /* literal bound: refuse statically-empty trips here; a parameter
           bound is guarded at run time (non-positive length skips the store,
           which is exactly what zero trips do). */
        if (!out->k_is_arg && (le ? c0v > kv : c0v >= kv))
            return 0;
    }
    /* body: the head test's own loads are not the store's - start counting
       after the `if` (ip + its size). Exactly two get_loc (one must read g,
       the other the container), exactly one literal push 0..255, exactly one
       put, and nothing else but shuffling/skeleton. */
    {
        int loc_g = 0, loc_other = 0, lits = 0;
        double litval = 0;
        int body = ip + (ifop == OP_if_false8 ? 2 : 5);

        for (q = body; q <= back; ) {
            int qo = (int)pc[q];

            qsz = whale_op_size_of(qo);
            if (qsz <= 0 || q + qsz > len)
                return 0;
            if (qo == OP_goto8 || qo == OP_goto || qo == OP_if_false8 ||
                qo == OP_if_false || qo == OP_if_true8 || qo == OP_if_true) {
                int t2 = -1;

                if ((qo == OP_goto8 || qo == OP_if_false8 || qo == OP_if_true8) &&
                    q + 1 < len)
                    t2 = q + 1 + (int8_t)pc[q + 1];
                else if (q + 4 < len)
                    t2 = q + 1 + (int32_t)whale_get_u32(pc + q + 1);
                if (t2 < head || t2 > back) {
                    int is_head_test = (q == ip);
                    int is_back_edge = (q == back);

                    if (!((t2 == exitp && is_head_test) || (t2 == head && is_back_edge)))
                        return 0;
                }
                q += qsz;
                continue;
            }
            if (qo == OP_put_array_el) {
                if (puts != 0)
                    return 0;
                puts++;
                q += qsz;
                continue;
            }
            {
                int li = -1, ll = 0;
                double pv = 0;
                int pl = 0;

                if (whale_get_loc_at(pc, len, q, var_count, &li, &ll)) {
                    if (li == g)
                        loc_g++;
                    else
                        loc_other++;
                    q += qsz;
                    continue;
                }
                if (whale_push_lit(pc, len, q, &pv, &pl)) {
                    if (pv < 0 || pv > 255 || pv != (double)(int)pv)
                        return 0;
                    lits++;
                    litval = pv;
                    q += qsz;
                    continue;
                }
            }
            {
                int w = whale_writes_local(qo, pc, q);

                if (w == g) {
                    if (q == back - 2)
                        writes++;
                    else
                        return 0;
                } else if (w >= 0) {
                    return 0;
                }
            }
            /* stack shuffling around the store is fine; calls and anything
               with effects is not */
            switch (qo) {
            case OP_swap: case OP_dup: case OP_nip: case OP_nip1:
            case OP_drop: case OP_to_propkey: case OP_to_propkey2:
            case OP_is_undefined_or_null:
                break;
            default:
                if (!whale_is_pure_num_op(qo))
                    return 0;
                break;
            }
            q += qsz;
        }
        if (writes != 1 || puts != 1 || loc_g != 1 || loc_other != 1 ||
            lits != 1)
            return 0;
        cv = litval;
    }
    {
        int k;

        for (k = 0; k < call_n; k++)
            if (call_pos[k] >= head && call_pos[k] <= back)
                return 0;
    }
    {
        int qq;

        for (qq = head + 1; qq <= back; qq++)
            if (loop_back[qq] >= 0)
                return 0;
    }
    out->g = g;
    out->c0 = c0v;
    out->k = kv;
    out->le = le;
    out->c = cv;
    out->exitp = exitp;
    return 1;
}

static WhaleVExpr *whale_vexpr;   /* the pending expression of each stack slot */
static uint8_t    *whale_vmat;    /* 1 = already forced into a variable */

/* Which C variable a stack slot currently lives in.
   
   TinyCC has no register allocator, so a folded expression is spilled into a
   named double. That name must not be reused once anything has inlined it: a
   pending expression records the name as a token, so rewriting the variable
   afterwards would change the value the pending expression reads. Each
   materialisation therefore takes a fresh name, and `v<k>` is only ever the
   *first* one. References go through whale_vname[k].
   
   Indexed by operand-stack slot, and the stack can reach
   stack_size + WHALE_INLINE_EXTRA (an inlined body pushes above the caller's
   declared depth). Sizing this by WHALE_JIT_MAX_SLOTS alone was an
   out-of-bounds write for any function with stack_size near the cap:
   `whale_vname[sp] = nm` at sp >= 64 landed in whatever static followed,
   which is why a wrong answer appeared or vanished depending on the
   process's memory layout. */
/* WHALE_VR_MAX lives in whale_jit.h now: the engine's var_ref helpers bound
   `idx` by it too, so it has to be visible from both translation units. */
#define WHALE_STACK_SLOTS (WHALE_JIT_MAX_SLOTS + WHALE_INLINE_EXTRA + 1)
static int whale_vname[WHALE_STACK_SLOTS];  /* slot -> name number */
/* Single-assignment constant locals: lo_c[d] means local d is a compile-time
   constant lo_cv[d] everywhere afterwards. Written by put_loc (fast path and
   generic path), read by the analyser and by local_inline below - a deferred
   local that turns out to be a constant must inline as the literal, not as
   the variable that will only hold it after the flush. */
static uint8_t whale_lo_c[WHALE_JIT_MAX_SLOTS];
static double whale_lo_cv[WHALE_JIT_MAX_SLOTS];
/* Diagnostics: how many times fold_inline_expr was handed a range that no longer
   points at an expression. See the note in its body. */
int whale_empty_ranges;
/* Which pool entry a local / stack slot holds a *function* for, or -1. Filled by
   the pre-scan from 'fclosure' + 'put_locN', and read when a call is expanded. */
static int whale_loc_fn[WHALE_JIT_MAX_SLOTS];
/* Which locals hold an object built in this body - 'object' followed by a store to
   that local, the same shape as whale_loc_fn above. Filled by the pre-scan (which
   already walks every opcode and already watches for exactly this pattern for
   fclosure) and read when the object is created, because whether it can be unboxed
   depends on the field accesses that come later. */
static uint8_t whale_loc_obj[WHALE_JIT_MAX_SLOTS];
static int whale_obj_pending;
/* `undefined` was pushed only to be returned. Set by OP_undefined when the next
   instruction is OP_return, so the return takes its no-value path instead of
   parking a value - the slot it would have taken is often the last one. */
static int whale_undef_ret;
/* Whether this function hands an object back. If it does, the objects it builds have to
   be real ones - they leave, and another compilation will meet them. If it does not, the
   frame-column path stays, which needs no allocation and is already fast. Set by the scan
   pass, read when an object literal is compiled. */
static int whale_ret_obj_g;
/* Which line bailed. Every goto out sets it, so the diagnostic at out: can name the exact place instead of making the reader guess from pos/op - the position reported is often a jump target, not the reason. */
static int whale_out_line;
/* An opcode this pass cannot lower does not have to sink the whole function.
   whale_step_emit hands that single instruction to the engine's step path and
   the rest of the function stays native; only if even that refuses does the
   function fall back to interpreting, as before. Control-flow opcodes are
   refused inside whale_step_emit itself, so the hand-over is wired in at every
   bail site instead of each site having to ask first. */
#define WHALE_STEP_INSTEAD_OF_BAILING()                                    \
    do {                                                                   \
        if (whale_step_emit(op, pos, &sp, cur, var_count, stack_size,       \
                            handler))                                      \
            goto whale_next_op;                                             \
        if (whale_fail_env("WHALE_JIT_DUMP"))                               \
            fprintf(stderr, "[bail-step] pos=%d op=%d (%s) sp=%d objs=%d line=%d\n", \
                    pos, op, whale_op_name(op), sp, whale_objs, __LINE__);     \
        whale_out_line = __LINE__;                                          \
        goto out;                                                           \
    } while (0)
/* Whether the current call has an argument that is not a plain number. A self-call
   with one cannot take the self-recursion path, because that path packs its
   arguments into a double array. Set just before the call routes. */
static int whale_call_obj_arg;
/* Which pool entry the stack slot holds a function for. Indexed by operand
   stack slot, so it needs the same headroom as whale_vname (an inlined body
   pushes above the caller's declared depth). */
static int whale_slot_fn[WHALE_STACK_SLOTS];
/* Set for a stack slot that holds `this` (OP_push_this parks it there).

   `this` is the one object a function cannot lay out: it is a different
   instance on every call, while a layout reads its columns once and reuses
   them for the rest of the body. Measured: `get(){ return this.x; }` answered
   the previous receiver's field for every call after the first compiled one -
   a, b, c read as 1, 2, 2. */
static int whale_slot_this[WHALE_STACK_SLOTS];
static int whale_vserial;                     /* next unused name number */
/* Set when a materialisation needed a name the prologue never declared (see
   fold_materialize). The walk stops at the next opcode boundary and the
   function keeps the interpreter, instead of emitting C that names a variable
   that does not exist. */
static int whale_gen_too_many_names;
/* The caller's operand-stack size for this compilation: the prologue declares
   stack_size + WHALE_VSER_MAX `v[]` slots, and fold_materialize() cannot see
   the local it comes from. */
static int whale_gen_stack_size;
/* The bytecode length of the function being compiled: the upper bound on how
   many names fold_materialize can hand out (see WHALE_VTAIL). */
static int whale_gen_len;

/* Grow the folding workspace. Installed into the token sink, which owns no
   buffers of its own: it appends through the pointers this file gives it, so
   the realloc has to happen here. A function with more tokens than the initial
   size is ordinary generated code, not an error. */
static int whale_gw_grow(int need)
{
    int ncap = gw_cap > 0 ? gw_cap : WHALE_TOK_INIT;
    int *t;
    double *d;

    while (ncap < need)
        ncap *= 2;
    t = (int *)realloc(gw_tok, (size_t)ncap * sizeof(int));
    if (!t)
        return 0;
    gw_tok = t;
    d = (double *)realloc(gw_num, (size_t)ncap * sizeof(double));
    if (!d)
        return 0;
    gw_num = d;
    gw_cap = ncap;
    JS_WhaleTokSinkMove(gw_tok, gw_num, gw_cap);
    return 1;
}

/* Everything encoded from now on goes into the workspace. */
static void fold_begin(void)
{
    if (gw_cap == 0) {
        gw_tok = (int *)malloc((size_t)WHALE_TOK_INIT * sizeof(int));
        gw_num = (double *)malloc((size_t)WHALE_TOK_INIT * sizeof(double));
        gw_cap = (gw_tok && gw_num) ? WHALE_TOK_INIT : 0;
    }
    if (go_cap == 0) {
        go_tok = (int *)malloc((size_t)WHALE_TOK_INIT * sizeof(int));
        go_num = (double *)malloc((size_t)WHALE_TOK_INIT * sizeof(double));
        go_cap = (go_tok && go_num) ? WHALE_TOK_INIT : 0;
    }
    /* A previous compile that bailed inside a loop left the output aimed at
       that loop's buffer: loop_begin() switches whale_out_* to it, and the
       `goto out` on a bail skips loop_end(), which is the only place that
       switches back. fold_begin() used to reset only go_len, so the next
       function's tokens were appended to the dead loop body - and when that
       body was finally handed on it carried the previous function's code
       (`run` bailed, `c` compiled, and c's unit held run's loop: `'L1'
       undeclared`, 2377 tokens for a 6-byte function). Resetting the depth
       here also stops every later loop from seeing a phantom enclosing loop.
       The loop buffers themselves are kept: loop_begin() reuses them. */
    whale_loop_depth = 0;
    whale_out_tok = go_tok;
    whale_out_num = go_num;
    whale_out_len = &go_len;
    whale_out_cap = &go_cap;
    whale_out_owner = 0;
    go_len = 0;
    JS_WhaleTokSinkSetGrow(whale_gw_grow);
    JS_WhaleTokSink(gw_tok, gw_num, gw_cap);
    /* fresh name space for this function's materialised slots */
    whale_vserial = 0;
    whale_vpin_next = 0;
    whale_gen_too_many_names = 0;
    whale_empty_ranges = 0;
    /* no comma sequence carries across compilations (stale base/len would
       alias the fresh output). */
    whale_comma_open = 0;
    whale_comma_out = NULL;
    whale_comma_base = 0;
    whale_comma_len = 0;

    memset(whale_vname, 0, sizeof(whale_vname));
}

static int fold_mark(void)
{
    return JS_WhaleTokSinkLen();
}

/* Parked JSValues and struct columns are addressed by their type word.
   A later CFG merge must find neither old expression tokens nor a numeric
   temporary left by the previous occupant of this stack position. */
static void fold_forget(int k)
{
    whale_vexpr[k] = (WhaleVExpr){0};
    whale_vmat[k] = 0;
    whale_vname[k] = -1;
}

/* A value whose expression grows past this many tokens is materialised right
   away. Without a ceiling, inlining a value used many times (a comparison
   inlined three times, say) could grow the function exponentially.

   A variable rather than a constant, because the right ceiling depends on the
   shape of the function. 24 was picked while measuring pinned registers, where a
   long expression competes with the pinned set for TinyCC's evaluation stack. A
   function with no object work at all - `bitops` is nothing but int32 arithmetic
   - has nothing to compete with, and a ceiling that low there only forces every
   intermediate through memory: with 24 the bitops loop stored and reloaded for
   each of its five operations. */
static int whale_expr_max = 24;

static void fold_materialize(int k);
static void fold_commit(int mark);
/* (whale_comma_close fwd-declared at the top, next to wsrc). */

/* Record [mark, now) as the value of stack slot k, with loop-invariance inv.
   inv is a parameter rather than a post-hoc write-back for one reason: a
   range that grew past the length ceiling is materialised right here, inside
   this call, and the hoist decision reads inv then - a value written back
   afterwards arrives one materialisation too late (measured: the div in
   nested's chain materialised with inv=0 and never hoisted, because the
   binop's AND landed after fold_set returned).

   Only the emitters that can prove invariance pass nonzero (literal pushes,
   get_arg, binop AND, constant/unwritten-local reads). In particular a
   helper/call result must never inherit its arguments' invariance - hoisting
   a call out of a loop repeats the first iteration's value forever. */
static void fold_set(int k, int mark, int inv)
{
    whale_vexpr[k].off = mark;
    whale_vexpr[k].len = JS_WhaleTokSinkLen() - mark;
    whale_vmat[k] = 0;
    whale_vexpr[k].inv = (uint8_t)(inv ? 1 : 0);
    /* overlong expressions take their own statement (a long chain inside a
       comma sequence risks spilling inside TCC's expression evaluator -
       the fused statement would be worse than two plain ones). NB: this
       fires for sub-expressions too (a guard arm's fold_set inside a `%`
       guard) - those must NOT close the sequence (the `;` would land
       mid-expression and unbalance parens). Only statement-level
       materialisations (fold_materialize/local_materialize called directly,
       not from here) join or break sequences; here just materialise. */
    if (whale_vexpr[k].len > whale_expr_max) {
        /* Statements commit eagerly and completely (see fold_materialize),
           so a sub-expression's store cannot disturb any outer sequence:
           the output-tail adjacency test simply fails afterwards and the
           outer store starts a fresh statement. No save/restore needed. */
        fold_materialize(k);
    }
}

/* fold_set() without the length ceiling.

   The ceiling exists so an overlong pending expression becomes its own
   statement instead of sitting inside a longer comma sequence, where it would
   make TinyCC's expression evaluator spill. That reasoning is about *deferred*
   ranges - ranges some later opcode may inline. A range that is going to be
   consumed immediately, in the very next statement, has nothing to defer to,
   and applying the ceiling to it does real damage: the compare-into-branch
   fusion builds `<cmp>` and then folds it into the branch, and when the
   comparison is longer than the ceiling (minmax's `v < lo` is 25 tokens
   against a 24 limit only because the operands carry their full expression)
   the fold_set spilled it to `_wsv[0]` and re-tested the temporary - two extra
   memory ops per loop trip, in the one place the fusion exists to remove them. */
static void fold_set_nocap(int k, int mark, int inv)
{
    whale_vexpr[k].off = mark;
    whale_vexpr[k].len = JS_WhaleTokSinkLen() - mark;
    whale_vmat[k] = 0;
    whale_vexpr[k].inv = (uint8_t)(inv ? 1 : 0);
}

/* Loop-invariance of a peephole load operand: literals and parameters are
   constant; a local read is invariant iff the loop body never writes it. */
static int whale_load_inv(int kind, int idx)
{
    if (kind == WLD_INT || kind == WLD_REAL || kind == WLD_ARG)
        return 1;
    if (kind == WLD_SLOT)
        return whale_local_invariant(idx);
    return 0;
}

/* Append an expression range to what is being built right now.

   Always parenthesised: a folded value can be a comparison or a `?:`, and
   precedence then matters - `if (x < y ? 1 : 0 == 0)` parses as
   `x < y ? 1 : (0 == 0)`, i.e. always true, so the loop never runs. */
static void fold_inline_expr(const WhaleVExpr *e)
{
    int i;

    wt('(');
    for (i = 0; i < e->len; i++)
        JS_WhaleTokPush(gw_tok[e->off + i], gw_num[e->off + i]);
    wt(')');
}

/* Append the value of slot k to what is being built right now. */
static void fold_inline(int k)
{
    if (getenv("WHALE_EMPTY_DBG") && !whale_vmat[k] && whale_vexpr[k].len == 0)
        fprintf(stderr, "[empty] slot=%d (len=0, off=%d)\n", k, whale_vexpr[k].off);
    if (whale_vmat[k]) {
        wt_vname(whale_vname[k]);   /* already a real variable */
        return;
    }
    fold_inline_expr(&whale_vexpr[k]);
}

/* Is slot k's whole pending expression one numeric literal, and if so what is
   its value? The token id check is load-bearing: a variable is also a single
   token, and reading the sink's number array for it would return garbage. Only
   TOK_CINT/TOK_CDOUBLE entries carry their value there (see wt_int/wt_num). */
static int whale_lit_val(int k, double *out)
{
    int t;

    if (whale_vmat[k] || whale_vexpr[k].len != 1)
        return 0;
    t = gw_tok[whale_vexpr[k].off];
    if (t != JS_WhaleTokCInt() && t != JS_WhaleTokCDouble())
        return 0;
    *out = gw_num[whale_vexpr[k].off];
    return 1;
}

/* Is this literal exactly +0? `x - 0.0` keeps x (including -0 - 0 == -0), but
   `x - (-0.0)` does not: for x = -0 it yields +0. So the sign matters, and a
   plain `v == 0.0` test would fold the second case wrongly. (1/+0 is +inf,
   1/-0 is -inf.) */
static int whale_lit_is_pos_zero(double v)
{
    return v == 0.0 && !(1.0 / v < 0.0);
}

/* Is slot k's whole pending expression just the variable L<d>, possibly
   parenthesised? That is what an algebraic identity leaves behind
   (`s = s * 1.0` folds to `s`), and storing it would be a store of a value
   into itself. */
static int whale_expr_is_self(int k, int d)
{
    char lb[32];
    int lid, off, len, i;

    if (whale_vmat[k])
        return 0;
    off = whale_vexpr[k].off;
    len = whale_vexpr[k].len;
    snprintf(lb, sizeof(lb), "L%d", d);
    lid = JS_WhaleTokIdent(lb);
    i = 0;
    while (i < len && gw_tok[off + i] == '(')
        i++;
    if (i >= len || gw_tok[off + i] != lid)
        return 0;
    i++;
    while (i < len && gw_tok[off + i] == ')')
        i++;
    return i == len;
}

/* Emit ToInt32 of slot k. The helper is only needed for the modulo-2^32 wrap:
   a value already in the int32 range just needs a truncating cast, and that is
   the common case here (loop counters, small integers). So the range test is
   inlined and the call stays on the cold branch.
   
   Repeating the operand is what makes this pay: it is done only when the value
   is a plain variable or a short expression, which is exactly the shape the
   bitwise operators see. Without this, every bitwise operand paid a helper
   call whose fmod() dominated the loop. */
static void fold_toint32(int k, int t)
{
    /* A literal int32 constant needs no conversion at all: emit it as an
       integer literal. Bitwise code is full of these (255, 3, 1, 0xffff). */
    if (t == WHALE_T_ICONST && !whale_vmat[k] && whale_vexpr[k].len == 1) {
        wt_int((int)gw_num[whale_vexpr[k].off]);
        return;
    }
    /* A bare-int expression needs no conversion at all - it already is an
       int. This is the IBIT payoff: chained bitwise ops inline each other
       with zero casts between them.
       Only the *pending* expression is bare int. A materialised slot is a
       double lvalue (_wsv[] and _wv<n> are both double arrays), so emitting
       its name bare puts a double next to an int operand: `_wsv[1]` holding
       `((a & 15) | (b & 15))` produced `(<int> ^ _wsv[1])` and TinyCC
       rejected the unit with "invalid operands for binary operation", which
       cost x_mix its compilation. The value is in int32 range either way
       (every IBIT producer is a 32-bit operator), so a truncating cast is the
       whole conversion - no `(long long)` wrap needed. */
    if (t == WHALE_T_IBIT) {
        if (whale_vmat[k]) {
            wt('('); wk(JS_WK_INT); wt(')'); wt('('); fold_inline(k); wt(')');
            return;
        }
        fold_inline(k);
        return;
    }
    /* A value already known to be an in-range int32 truncates to itself, so
       a single (int) cast is the whole conversion - the (long long) step
       only exists to wrap out-of-range doubles. The C operator needs an int
       operand either way (double & double does not compile), and this keeps
       chained bitwise expressions short enough to stay out of _ws.v[]
       temporaries. */
    if (t == WHALE_T_I32 || t == WHALE_T_ICONST) {
        wt('('); wk(JS_WK_INT); wt(')'); wt('('); fold_inline(k); wt(')');
        return;
    }
    if (whale_type_is_num(t)) {
        wt('('); wk(JS_WK_INT); wt(')'); wt('('); wk(JS_WK_LONG); wk(JS_WK_LONG); wt(')');
        wt('('); fold_inline(k); wt(')');
        return;
    }

    /* Not a number at all - a string, an object, a parked value. ToNumber is the
       engine's job. */
    wt_id("JS_WhaleToInt32"); wt('('); fold_inline(k); wt(')');
}

/* Emit `a % b`. fmod() is a libm call and the operands here are usually small
   positive integers, where the C remainder is exactly the same value, so test
   that first and keep fmod() on the cold branch.
   
   Only strictly positive integers take the fast path. Zero and -0 are left to
   fmod() on purpose: a truncating cast turns -0 into +0, and `fmod(-0, n)` is
   -0 while `1/x` downstream would notice the difference. */
/* Resolve property `atom` of the object in slot `os` through cache pair `fc`,
   storing the result in `v<nm>`. Both the slot and the atom are compile-time
   constants, so the shape check is the whole cost once the shape settles - the
   resolution only runs again if a property is added or removed. Reading the
   value itself is inlined: a helper call per access lands at interpreter speed,
   which is where the first version of this sat. */
static int whale_prof_two_shapes(unsigned off);
static unsigned whale_prof_two_off;
/* Emit a deopt-census call: JS_WhaleDeoptWhy(ctx, code) with 0=guard,
   1=shape-miss, 2=tag-miss. Call only inside deopt branches (never steady),
   right next to `*deopt = 1`, so the steady path pays nothing. Guard-class
   exits (entry guards, arg unbox) deliberately emit NO call: they sit right
   before int-region loops, and even one extra call in that branch moves the
   loop alignment enough to cost 30-50% on pure-numeric loops (measured,
   <110>). Guard deopts are derived instead: total - shape - tag. */
static void whale_emit_deopt_why(int code)
{
    wt_id("JS_WhaleDeoptWhy"); wt('('); wt_id("ctx"); wt(','); wt_int(code); wt(')'); wt(';');
}

/* Convert local `k` from the type the back edge carries (`back`) into the one
   the loop head was emitted against (`head`), or answer 0 when no conversion
   exists and the caller has to refuse the function.

   The head's snapshot comes from the entry edge, so the body was emitted
   reading that local in the entry edge's domain: a double in `L<k>` when it
   typed a number, a parked value in an object slot when it typed a slot. A
   back edge carrying the other kind has to arrive in the same domain.

   Number and parked value convert in both directions. The numeric direction
   deopts when the parked value is not a number - the one case the emitted body
   cannot have been built for, and the reason this is a guard and not a cast.
   Anything else (a laid-out struct, whose storage is the frame columns and not
   a value at all) has no conversion and still refuses. */
static int whale_backedge_convert(int k, whale_ty_t head, whale_ty_t back)
{
    int fm;

    if (k < 0 || k >= WHALE_JIT_MAX_SLOTS)
        return 0;
    if (whale_lo_c[k])
        return 0;                       /* the head reads the constant, not L<k> */
    if (whale_int_ok && whale_int_mirror[k] && whale_int_in)
        return 0;                       /* the head reads I<k>, not L<k> */
    if (whale_type_is_num(head) && WHALE_IS_SLOT(back)) {
        fm = fold_mark();
        wt_slot("L", k); wt('=');
        wt_id("JS_WhaleSlotNum"); wt('('); wt_id("ctx"); wt(',');
        wt_int(WHALE_SLOT(back)); wt(','); wt_id("deopt"); wt(')'); wt(';');
        wk(JS_WK_IF); wt('('); wt('*'); wt_id("deopt"); wt(')'); wt('{');
        whale_emit_deopt_why(2);
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        fold_commit(fm);
        return 1;
    }
    if (WHALE_IS_SLOT(head) && whale_type_is_num(back)) {
        fm = fold_mark();
        wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');
        wt_int(WHALE_SLOT(head)); wt(','); wt_slot("L", k); wt(')'); wt(';');
        fold_commit(fm);
        return 1;
    }
    return 0;
}

/* The continuation was compiled against the entry snapshot. Both an actual
   goto and the synthetic jump closing a rotated for-of body must restore
   that representation. Otherwise a sum parked as a JSValue updates its slot
   while the following iteration and return still read the old double. */
static int whale_reconcile_backedge(int target, const whale_ty_t *head,
                                    whale_ty_t *cur, int var_count)
{
    for (int k = 0; k < var_count; k++) {
        if (!whale_backedge_type_conflict(head[k], cur[k]))
            continue;
        if (!whale_backedge_convert(k, head[k], cur[k])) {
            if (whale_dbg_env("WHALE_MERGE_DBG"))
                fprintf(stderr, "[backedge-refuse] tgt=%d slot=%d prev=%d now=%d\n",
                        target, k, head[k], cur[k]);
            return 0;
        }
        cur[k] = head[k];
    }
    return 1;
}

/* Every numeric field path, including both polymorphic cache hits, must
   leave the core on a tag miss. The cold helper sets deopt and returns a
   placeholder zero. Using it could call a helper with the wrong argument,
   write it back to a field or leak an owned return value on deopt. */
static void whale_emit_field_number(int fc, int nm)
{
    wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(8); wt(')');
    wt_arr("v", nm); wt('='); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt(';');
    wk(JS_WK_ELSE); wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(0); wt(')');
    wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
    wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("int32"); wt(';');
    wk(JS_WK_ELSE); wk(JS_WK_RETURN); wt_id("JS_WhaleObjValueNum"); wt('(');
    wt_id("ctx"); wt(','); wt_arr("fp", fc); wt(','); wt_id("deopt"); wt(')'); wt(';');
}

static void fold_obj_field_load(int os, int atom, int fc, int fc2, int nm,
                                  int stable)
{
    int fm = fold_mark();

    /* `stable` means the shape cannot change for the rest of the function: the
       object cannot escape (no calls) and every store targets a field the
       literal already defined. The resolution then happens once and the shape
       check disappears entirely, which is the difference between beating the
       interpreter and merely matching it.
       Two states, one check: `fv == fver + 1` means this call already ran the
       full path below (resolve + tag normalisation), so the steady state is a
       direct `fp->u.float64` load with no check, no call, no tag dispatch.
       The first trip runs the full path: resolve, null check, value load with
       tag dispatch, and - when the tag was not already 8 - a write-back that
       normalises the field to float64. Past that the tag is provably 8: only
       numbers ever reach the steady state (anything else deopts - the value
       helper above unconditionally does, the store resolve below admits only
       8/0 and every numeric store writes 8), and the shape cannot change
       (that is what `stable` promises). `_wsc` is zeroed per call, so a fresh
       call re-runs the full path; a re-JIT gets a fresh `_wsc` too.
       Single-shape only: when the site saw two shapes (poly-2 below, fc2
       allocated) the same slot alternates identities and the fv mark cannot
       tell them apart - that case falls through to the poly branch. */
    if (stable && fc2 < 0) {
        wk(JS_WK_IF); wt('('); wt_arr("fv", fc); wt_op(JS_OP_NE);
        wt_id("_wsc"); wt('.'); wt_id("fver"); wt('+'); wt_int(1); wt(')'); wt('{');
        wt_arr("fp", fc); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc); wt(')'); wt(';');
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc); wt(')'); wt('{');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(1); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        whale_emit_field_number(fc, nm);
        /* normalise: the value just loaded is a number (anything else deopted
           inside the dispatch above), so writing it back as float64 makes the
           tag 8 for every later trip. One extra store on the first trip only. */
        wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt('=');
        wt_arr("v", nm); wt(';');
        wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
        wt_arr("fv", fc); wt('='); wt_id("_wsc"); wt('.'); wt_id("fver"); wt('+'); wt_int(1); wt(';');
        wt('}');
        wt_arr("v", nm); wt('='); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt(';');
        fold_commit(fm);
        return;
    }
    /* Polymorphic-2 (small polymorphic IC): the warm-up saw exactly two shapes
       at this site, alternating. One cache pair would re-resolve on every trip;
       two pairs (fc/fc2) hold one resolved pointer each. One ObjShape call per
       compare (two at most, short-circuited); only a third shape runs the full
       resolve (parked in the second pair, keeping the first-seen - hottest -
       entry pinned). No shape universe is fenced off: anything unresolvable
       still deopts exactly like the single-pair path below. */
    if (fc2 >= 0 && whale_prof_two_shapes(whale_prof_two_off)) {
        /* if (S==fsA) v=disp(fpA); else if (S==fsB) v=disp(fpB);
           else { fpB=FieldPtr; if (!fpB) deopt; v=disp(fpB); } */
        wk(JS_WK_IF); wt('(');
        wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')');
        wt_op(JS_OP_EQ); wt_arr("fs", fc); wt(')'); wt('{');
        whale_emit_field_number(fc, nm);
        wt('}'); wk(JS_WK_ELSE); wt('{');
        wk(JS_WK_IF); wt('(');
        wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')');
        wt_op(JS_OP_EQ); wt_arr("fs", fc2); wt(')'); wt('{');
        whale_emit_field_number(fc2, nm);
        wt('}'); wk(JS_WK_ELSE); wt('{');
        wt_arr("fp", fc2); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc2); wt(')'); wt(';');
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc2); wt(')'); wt('{');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(1); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        /* first fill parks in pair A too (it is still empty): afterwards A
           holds the first-seen shape and B the runner-up. */
        wk(JS_WK_IF); wt('('); wt_arr("fs", fc); wt_op(JS_OP_EQ); wt_int(0); wt(')'); wt('{');
        wt_arr("fp", fc); wt('='); wt_arr("fp", fc2); wt(';');
        wt_arr("fs", fc); wt('='); wt_arr("fs", fc2); wt(';');
        wt('}');
        whale_emit_field_number(fc2, nm);
        wt('}'); wt('}');
        fold_commit(fm);
        return;
    }
    wk(JS_WK_IF); wt('('); wt_arr("fv", fc); wt_op(JS_OP_NE); wt_id("_wsc"); wt('.'); wt_id("fver");
    wt_op(JS_OP_OR); wt_arr("fs", fc); wt_op(JS_OP_NE);
    wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
    wt('{');
    wt_arr("fp", fc); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
    wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc); wt(')'); wt(';');
    wt_arr("fv", fc); wt('='); wt_id("_wsc"); wt('.'); wt_id("fver"); wt(';');
    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc); wt(')'); wt('{');
    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    wt('}');
    /* int32 or float64 inline; anything else hands off to the cold helper.
       Assignment, not a declaration: the prologue already declared every v<n>. */
    whale_emit_field_number(fc, nm);
    fold_commit(fm);
}

/* Field-access stability for one access site: the object's shape cannot
   change for the rest of this call, so cached field pointers (VAL/OBJ
   slots) and layout columns (STRUCT) stay valid. Takes the function-level
   proof as a parameter (it lives in whale_jit_gen locals, out of reach
   here): call sites pass `whale_shape_stable || prof(pos)`.
   OBJ slots: the function-level proof suffices. VAL slots - where every
   object local unifies, so a plain IS_OBJ test is dead for locals - need
   additionally that no loop body can swap the slot's identity: no bytecode
   call (which could hand the object out for reshaping; helper calls from
   lowering cannot) and no fresh object or store into an object local in a
   loop. STRUCT columns ride the same proof (columns derive from the shape).
   Field-value stores (put_field) never touch the identity. */
static int whale_field_stable(int ta, int shape_proved)
{
    if (!shape_proved)
        return 0;
    /* A loop that builds a fresh object into the same slot on every trip
       (or stores a new identity over an object local) swaps the object
       behind the slot, so a cached `fp` from the first trip names the
       first object's field for ever - measured: obj_literal_many answered
       61714 where the answer is 58392. whale_loop_shape_dirty is the
       function-level flag for exactly that; it has to gate OBJ too, not
       only the VAL/STRUCT arm below. */
    if (whale_loop_shape_dirty)
        return 0;
    if (WHALE_IS_OBJ(ta))
        return 1;
    if ((WHALE_IS_VAL(ta) || WHALE_IS_STRUCT(ta)) &&
        !whale_loop_has_bcall)
        return 1;
    return 0;
}

/* Resolve `atom` of the object in slot `os` through cache pair `fc` without
   loading anything, so a store can follow. Emits a deopt when the value it
   would overwrite is not a number: overwriting a reference without freeing it
   would leak. */
static void fold_obj_field_resolve(int os, int atom, int fc, int fc2,
                                     int stable)
{
    int fm = fold_mark();

    /* Steady-state twin of the load above: `fv == fver + 1` means resolved
       and tag-normalised, so a store needs no check at all - the call site's
       `fp->u.float64 = <value>` runs unconditionally (the tag is already 8
       and stays 8: only numbers are stored on this path). The first trip runs
       the full resolve plus the numeric-tag admission (8 or 0, else deopt -
       overwriting a reference without freeing it would leak). Single-shape
       only (see the load above): a poly-2 site falls through to its branch. */
    if (stable && fc2 < 0) {
        wk(JS_WK_IF); wt('('); wt_arr("fv", fc); wt_op(JS_OP_NE);
        wt_id("_wsc"); wt('.'); wt_id("fver"); wt('+'); wt_int(1); wt(')'); wt('{');
        wt_arr("fp", fc); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc); wt(')'); wt(';');
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc); wt(')'); wt('{');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(1); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(8); wt(')');
        wt('{'); wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(0); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}'); wt('}');
        wt_arr("fv", fc); wt('='); wt_id("_wsc"); wt('.'); wt_id("fver"); wt('+'); wt_int(1); wt(';');
        wt('}');
        fold_commit(fm);
        return;
    }
    /* Poly-2 store-side twin of the load above: pick the resolved pointer by
       shape, resolving into the second pair on a double miss. The call site's
       value store follows unconditionally in all three arms (it names fp[fc]
       after we normalise the choice into it). */
    if (fc2 >= 0 && whale_prof_two_shapes(whale_prof_two_off)) {
        wk(JS_WK_IF); wt('(');
        wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')');
        wt_op(JS_OP_NE); wt_arr("fs", fc); wt(')'); wt('{');
        wk(JS_WK_IF); wt('(');
        wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')');
        wt_op(JS_OP_EQ); wt_arr("fs", fc2); wt(')'); wt('{');
        wt_arr("fp", fc); wt('='); wt_arr("fp", fc2); wt(';');
        wt('}'); wk(JS_WK_ELSE); wt('{');
        wt_arr("fp", fc2); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc2); wt(')'); wt(';');
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc2); wt(')'); wt('{');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(1); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        wk(JS_WK_IF); wt('('); wt_arr("fp", fc2); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(8); wt(')');
        wt('{'); wk(JS_WK_IF); wt('('); wt_arr("fp", fc2); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(0); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(2); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}'); wt('}');
        /* first fill parks in pair A too (it is still empty): afterwards A
           holds the first-seen shape and B the runner-up. */
        wk(JS_WK_IF); wt('('); wt_arr("fs", fc); wt_op(JS_OP_EQ); wt_int(0); wt(')'); wt('{');
        wt_arr("fp", fc); wt('='); wt_arr("fp", fc2); wt(';');
        wt_arr("fs", fc); wt('='); wt_arr("fs", fc2); wt(';');
        wt('}'); wk(JS_WK_ELSE); wt('{');
        wt_arr("fp", fc); wt('='); wt_arr("fp", fc2); wt(';');
        wt('}');
        wt('}'); wt('}');
        fold_commit(fm);
        return;
    }
    wk(JS_WK_IF); wt('('); wt_arr("fv", fc); wt_op(JS_OP_NE); wt_id("_wsc"); wt('.'); wt_id("fver");
    wt_op(JS_OP_OR); wt_arr("fs", fc); wt_op(JS_OP_NE);
    wt_id("JS_WhaleObjShape"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
    wt('{');
    wt_arr("fp", fc); wt('='); wt_id("JS_WhaleObjFieldPtr"); wt('(');
    wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("fs", fc); wt(')'); wt(';');
    wt_arr("fv", fc); wt('='); wt_id("_wsc"); wt('.'); wt_id("fver"); wt(';');
    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("fp", fc); wt(')'); wt('{');
    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    wt('}');
    wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(8); wt(')');
    wt('{'); wk(JS_WK_IF); wt('('); wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(0); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); whale_emit_deopt_why(2); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}'); wt('}');
    fold_commit(fm);
}

static void fold_mod(int ka, int kb)
{

    int repeat = (whale_vmat[ka] || whale_vexpr[ka].len <= 8) &&
                 (whale_vmat[kb] || whale_vexpr[kb].len <= 8);

    if (!repeat) {
        wt_id("fmod"); wt('('); fold_inline(ka); wt(','); fold_inline(kb); wt(')');
        return;
    }
    wt('(');
    /* cheap range tests first, the integrality test last */
    wt('('); fold_inline(ka); wt_op(JS_OP_GT); wt_int(0); wt(')'); wt_op(JS_OP_AND);
    wt('('); fold_inline(kb); wt_op(JS_OP_GT); wt_int(0); wt(')'); wt_op(JS_OP_AND);
    wt('('); fold_inline(ka); wt_op(JS_OP_LE); wt_num(2147483647.0); wt(')'); wt_op(JS_OP_AND);
    wt('('); fold_inline(kb); wt_op(JS_OP_LE); wt_num(2147483647.0); wt(')'); wt_op(JS_OP_AND);
    wt('('); fold_inline(ka); wt_op(JS_OP_EQ); wt('('); wk(JS_WK_INT); wt(')'); fold_inline(ka); wt(')'); wt_op(JS_OP_AND);
    wt('('); fold_inline(kb); wt_op(JS_OP_EQ); wt('('); wk(JS_WK_INT); wt(')'); fold_inline(kb); wt(')');
    wt('?'); wt('('); wk(JS_WK_DOUBLE); wt(')'); wt('(');
    wt('('); wk(JS_WK_INT); wt(')'); fold_inline(ka); wt('%'); wt('('); wk(JS_WK_INT); wt(')'); fold_inline(kb);
    wt(')');
    wt(':'); wt_id("fmod"); wt('('); fold_inline(ka); wt(','); fold_inline(kb); wt(')');
    wt(')');
}

/* Make room for `need` more tokens in the buffer whale_out_* names.

   Every writer used to check against a fixed 32768 and give up silently, which
   turned "this function is large" into "this function is refused" (and, before
   the overflow flag existed, into a corrupt stream). Growing instead is the
   only answer that keeps a large function compiling: the buffers hold one
   function's tokens, and how many that is depends on the program, not on the
   engine. */
static int whale_out_reserve(int need)
{
    int want = *whale_out_len + need;
    int cap = whale_out_cap ? *whale_out_cap : 0;
    int ncap;
    int *t;
    double *d;

    if (want <= cap)
        return 1;
    ncap = cap > 0 ? cap : WHALE_TOK_INIT;
    while (ncap < want)
        ncap *= 2;
    t = (int *)realloc(whale_out_tok, (size_t)ncap * sizeof(int));
    if (!t)
        return 0;
    whale_out_tok = t;
    d = (double *)realloc(whale_out_num, (size_t)ncap * sizeof(double));
    if (!d)
        return 0;
    whale_out_num = d;
    /* The buffer's OWNER has to follow the realloc too. whale_out_tok is only
       the working pointer; go_tok (and each loop's l->tok) is what the next
       switch back to that buffer restores from, and leaving it aimed at the
       freed block is a use-after-free that reads as a corrupt token stream -
       "identifier expected", "duplicate label 'L11'". */
    if (whale_out_owner == 0) {
        go_tok = whale_out_tok;
        go_num = whale_out_num;
        go_cap = ncap;
    } else if (whale_out_owner > 0) {
        WhaleLoop *lo = &whale_loops[whale_out_owner - 1];

        lo->tok = whale_out_tok;
        lo->num = whale_out_num;
        lo->cap = ncap;
    } else {
        whale_inline_tok = whale_out_tok;
        whale_inline_num = whale_out_num;
    }
    if (whale_out_cap)
        *whale_out_cap = ncap;
    return 1;
}

/* Copy the token range [mark, now) to the current output. */
static void fold_commit(int mark)
{
    int i, n = JS_WhaleTokSinkLen();

    if (n <= mark)
        return;
    if (!whale_out_reserve(n - mark)) {
        whale_gen_too_many_names = 1;   /* out of memory: refuse, do not truncate */
        return;
    }
    for (i = mark; i < n; i++) {
        whale_out_num[*whale_out_len] = gw_num[i];
        whale_out_tok[(*whale_out_len)++] = gw_tok[i];
    }
}

/* Comma-fused stores (notes <116>): consecutive pure stores
   (`L5=..; L4=..; L3=..`, no control flow / call / aliasing between them)
   fuse into one comma expression (`L5=.., L4=.., L3=..;`) - AST level, no
   new IR, tokens only. TCC treats it as one statement (one spill boundary
   instead of three).

   Buffering, not sink marks: a pending segment is committed to the output
   eagerly with its `;`, and continuation rewrites that tail. An open sequence
   is exactly one committed statement in the current output buffer whose tail
   is `... <expr> ;` - continuing pops the `;`, pushes `, <next-store> ;`.
   Helper-call statements between stores break the chain automatically (the
   output tail is no longer ours to rewrite).

   This replaced a sink-mark scheme (adjacent-in-sink meant continuation) that
   double-emitted: the eager commit that founded the sequence and the close
   that recommitted it overlapped (writeorder: `_wsv[0]=(E) [0]=(E);`). */
/* (state fwd-declared at the top, next to wsrc.) */
/* Close the open sequence, if any: it is already committed (with its `;`),
   so closing only clears the state. Called at every basic-block boundary
   (flush/jump/return/loop-buffer switch), before truncates, and at
   function end. */
static void whale_comma_close(void)
{
    whale_comma_open = 0;
}

/* Try to continue the open comma sequence: the current output must still end
   with our statement (`;` tail, same buffer, nothing appended since). Pops
   the `;`, pushes `,` - the caller then emits `<store> ;` into the sink and
   commits, so the fused statement is one commit, never two overlapping ones.
   Returns 1 on continuation, 0 for a fresh statement (caller closes first). */
static int whale_comma_continue(void)
{
    int *lenp = whale_out_len;

    if (!whale_comma_open || whale_comma_out != whale_out_tok)
        return 0;
    if (*lenp != whale_comma_base + whale_comma_len)
        return 0;
    if (whale_comma_len < 1 || whale_out_tok[*lenp - 1] != ';')
        return 0;
    /* pop the `;` (numbers travel alongside, keep them aligned) */
    (*lenp)--;
    wt(',');
    return 1;
}

/* WhaleJS: the loop buffer is ON.
 *
 * It hands a complete loop body to a loop-level pass, and that pass now exists -
 * this is where the native `for`/`while` gets built, from the loop table the
 * compiler produced (JSWhaleFuncInfo.loops) rather than from the goto structure.
 *
 * Two things had to be fixed before it could be switched back on: the body buffer
 * was 4096 while every writer bounds itself by the output capacity, so a longer
 * body ran past the end of l->tok; the buffer now grows like the output does
 * (see whale_out_reserve).
 * buffer is somehow full - and then the body is emitted straight into go_tok, which
 * is the bound the whole function is held to anyway. */
static int loop_begin(int head_pos, int back_pos)
{
    WhaleLoop *l;

    /* a comma sequence never crosses a buffer switch. */
    whale_comma_close();
    if (whale_loop_depth >= WHALE_LOOP_MAX)
        return 0;                       /* too deep: emit straight through */
    l = &whale_loops[whale_loop_depth];
    /* Allocated once and kept across compilations: the body buffer holds one
       loop body's tokens and grows with whale_out_reserve like the output
       does. A loop body is a slice of the function, so how big it is depends
       on the program. */
    if (!l->tok) {
        l->tok = (int *)malloc((size_t)WHALE_TOK_INIT * sizeof(int));
        l->num = (double *)malloc((size_t)WHALE_TOK_INIT * sizeof(double));
        if (!l->tok || !l->num)
            return 0;
        l->cap = WHALE_TOK_INIT;
    }
    l->len = 0;
    l->head_pos = head_pos;
    l->back_pos = back_pos;
    whale_loop_depth++;
    whale_out_tok = l->tok;
    whale_out_num = l->num;
    whale_out_len = &l->len;
    whale_out_cap = &l->cap;
    whale_out_owner = whale_loop_depth;   /* already incremented: 1-based */
    return 1;
}

/* Finish the innermost loop and hand its body on. This is where a loop-level
   optimisation would run - it gets the complete body at once. */
static int whale_loop_unroll(WhaleLoop *l, int trip, int g, int exitp);
static int whale_loop_unroll4(WhaleLoop *l, const WhaleIntLoop *ir);
static int whale_loop_memset_emit(WhaleLoop *l, const WhaleMemsetLoop *ms);
static int whale_loop_count_emit(WhaleLoop *l, const WhaleCountLoop *cs);
static void local_materialize(int d);
static void loop_end(void)
{
    WhaleLoop *l, *p;
    int i, n;

    /* same reason as loop_begin: no sequence crosses the switch. */
    whale_comma_close();
    if (whale_loop_depth <= 0)
        return;
    whale_loop_depth--;
    l = &whale_loops[whale_loop_depth];

    /* switch back to the enclosing output target first, then append the body */
    if (whale_loop_depth == 0) {
        whale_out_tok = go_tok;
        whale_out_num = go_num;
        whale_out_len = &go_len;
        whale_out_cap = &go_cap;
    whale_out_owner = 0;
    } else {
        p = &whale_loops[whale_loop_depth - 1];
        whale_out_tok = p->tok;
        whale_out_num = p->num;
        whale_out_len = &p->len;
        whale_out_cap = &p->cap;
        whale_out_owner = whale_loop_depth;
    }
    /* Small-trip-count unrolling: the body is complete in l->tok, so a proven
       `for (g = 0; g < K; g++)` (K <= 8) is expanded inline here instead of
       being emitted as a loop. Anything unexpected falls through to the
       plain append below - unrolling is best-effort, never load-bearing. */
    if (whale_loop_trip && l->head_pos >= 0 &&
        whale_loop_unroll(l, whale_loop_trip[l->head_pos],
                          whale_loop_trip_g[l->head_pos],
                          whale_loop_trip_exit[l->head_pos]))
        return;
    /* Memset loop: `for (g = C0; g <= K; g++) arr[g] = C` over a Uint8Array
       becomes one memset call. The TAU8 slot is confirmed from the body
       itself (the base-pointer resolve + the byte store), never from the
       typeless pass-1 scan. */
    if (whale_loop_memset && l->head_pos >= 0 &&
        whale_loop_memset_emit(l, &whale_loop_memset[l->head_pos]))
        return;
    /* Count loop: `for (g = C0; g <= K; g++) if (arr[g]) acc++` over a
       Uint8Array becomes one nonzero-count call. Same confirmation rule. */
    if (whale_loop_countrec && l->head_pos >= 0 &&
        whale_loop_count_emit(l, &whale_loop_countrec[l->head_pos]))
        return;
    /* General 4x unrolling of a recognised counted loop. Last, so the
       specialised transforms above win when they apply. */
    if (whale_loop_intreg && l->head_pos >= 0 &&
        whale_loop_unroll4(l, &whale_loop_intreg[l->head_pos]))
        return;
    n = l->len;
    if (n > 0 && !whale_out_reserve(n))
        return;
    for (i = 0; i < n; i++) {
        whale_out_num[*whale_out_len] = l->num[i];
        whale_out_tok[(*whale_out_len)++] = l->tok[i];
    }
}

/* Expand the completed body of a proven small loop inline: `for (g = 0;
   g < K; g++) body` becomes K copies of body with g spelled as 0..K-1.
   Returns 1 when the body was consumed (loop_end appends nothing more).

   Buffer shape (emitted in order): `Lhead:`, head flush stores, the head
   test branch `if (..) goto Lexit;`, the body, the back-edge `goto Lhead;`.
   The expansion keeps the head flush once, drops the head label, the test
   and the back edge, deletes the induction increment `Lg = (Lg+1);`, and
   renames every other inner label (`Ln:` / `goto Ln`) per copy so copies do
   not collide. The exit edge vanishes with the test: every copy runs, which
   is exactly what K trips do. Any shape surprise bails to 0 and the loop is
   emitted as before. */
static int whale_loop_unroll(WhaleLoop *l, int trip, int g, int exitp)
{
    int head, n, i;
    int headid, exitid, lgid;
    int cond_end, body_start, body_end, back_start;
    char lgname[32];

    if (trip <= 1 || trip > 8 || g < 0 || exitp < 0)
        return 0;
    head = l->head_pos;
    if (head < 0)
        return 0;
    n = l->len;
    if (n <= 0 || n > WHALE_UNROLL_MAX)
        return 0;
    snprintf(lgname, sizeof(lgname), "L%d", head);
    headid = JS_WhaleTokIdent(lgname);
    snprintf(lgname, sizeof(lgname), "L%d", exitp);
    exitid = JS_WhaleTokIdent(lgname);
    snprintf(lgname, sizeof(lgname), "L%d", g);
    lgid = JS_WhaleTokIdent(lgname);
    /* [0] must be the head label `Lhead:` */
    if (n < 2 || l->tok[0] != headid || l->tok[1] != ':') {
        return 0;
    }
    /* first `if` after the label ends the head part (flush stores + test) */
    cond_end = -1;
    for (i = 2; i < n; i++) {
        if (JS_WhaleTokIsKw(l->tok[i], JS_WK_IF)) {
            int j = i;

            while (j < n && l->tok[j] != ';')
                j++;
            if (j >= n)
                return 0;
            cond_end = j + 1;
            break;
        }
    }
    if (cond_end < 0)
        return 0;
    body_start = cond_end;
    /* trailing `goto Lhead;` is the back edge: exactly the last statement */
    back_start = -1;
    if (n - 3 >= body_start && l->tok[n - 1] == ';' &&
        l->tok[n - 2] == headid &&
        JS_WhaleTokIsKw(l->tok[n - 3], JS_WK_GOTO))
        back_start = n - 3;
    if (back_start < 0)
        return 0;
    body_end = back_start;
    /* Compile-time guard: trip is capped at 8, but a huge body times 8 is a
       huge function (compile time + icache). Cap the single body; anything
       bigger stays a loop. 2048 tokens is ~10x minmax's inner body. */
    if (body_end - body_start > 2048)
        return 0;
    {
        int k, j;

        /* inner labels first: every `Ln:` in the body (other than head and
           exit) is collected once, so both its definition and any forward
           `goto Ln` before it map to the same per-copy name. */
        int lab_old[32];
        int nlab = 0;

        for (j = body_start; j + 1 < body_end; j++) {
            if (l->tok[j + 1] == ':' && l->tok[j] != headid &&
                l->tok[j] != exitid && l->tok[j] != lgid) {
                int m, found = 0;

                for (m = 0; m < nlab; m++)
                    if (lab_old[m] == l->tok[j]) {
                        found = 1;
                        break;
                    }
                if (!found && nlab < 32)
                    lab_old[nlab++] = l->tok[j];
            }
        }
        /* `goto Lexit` must not appear (only the head test may leave, and it
           is deleted with the test); any other `goto Ln` must name a
           collected inner label. Otherwise the body has control flow this
           expander does not understand. */
        for (j = body_start; j + 2 < body_end; j++) {
            if (JS_WhaleTokIsKw(l->tok[j], JS_WK_GOTO) &&
                l->tok[j + 2] == ';') {
                int t = l->tok[j + 1];
                int m, ok = 0;

                if (t == exitid)
                    return 0;
                for (m = 0; m < nlab; m++)
                    if (lab_old[m] == t) {
                        ok = 1;
                        break;
                    }
                if (!ok)
                    return 0;
            }
        }
        /* head flush stores ([2, if_start)) go out once: they carry the
           values from before the loop. The head test itself (`if ... goto
           exit;`) dies with the loop (every copy runs). Find where the `if`
           starts so copies begin after it. */
        {
            int if_start = -1;

            for (if_start = 2; if_start < body_start; if_start++)
                if (JS_WhaleTokIsKw(l->tok[if_start], JS_WK_IF))
                    break;
            if (if_start >= body_start)
                return 0;
            for (j = 2; j < if_start && *whale_out_len < *whale_out_cap; j++) {
                whale_out_num[*whale_out_len] = l->num[j];
                whale_out_tok[(*whale_out_len)++] = l->tok[j];
            }
        }
        for (k = 0; k < trip; k++) {
            int lab_new[32];
            int m;

            for (m = 0; m < nlab; m++) {
                char nb[48];

                snprintf(nb, sizeof(nb), "Q%x_%d", (unsigned)lab_old[m], k);
                lab_new[m] = JS_WhaleTokIdent(nb);
            }
            for (j = body_start; j < body_end; j++) {
                int t = l->tok[j];
                double v = l->num[j];
                if (t == lgid) {
                    /* induction increment `Lg = ...;` dies (g is the literal
                       k in this copy); any other store to Lg would have
                       refused the trip, so `Lg =` always opens it. */
                    if (j + 1 < body_end && l->tok[j + 1] == '=') {
                        while (j < body_end && l->tok[j] != ';')
                            j++;
                        /* The increment may be comma-fused with the statement
                           before it (`acc = acc + j, j = j + 1;`), and the
                           comma is already in the output by now. Dropping
                           only `j = j + 1;` leaves it dangling, and the next
                           thing emitted - typically the loop's exit label -
                           lands behind it: `L0 = (L0+0), L23 : ...`, which
                           TinyCC reports as `'L23' undeclared`. Replace the
                           separator with the `;` the fused statement no
                           longer has, so the previous store stays a
                           statement. */
                        if (*whale_out_len > 0 &&
                            whale_out_tok[*whale_out_len - 1] == ',')
                            whale_out_tok[(*whale_out_len) - 1] = ';';
                        continue;
                    }
                    /* a read of the induction variable: the trip literal */
                    if (*whale_out_len < *whale_out_cap) {
                        whale_out_num[*whale_out_len] = (double)k;
                        whale_out_tok[(*whale_out_len)++] =
                            JS_WhaleTokCInt();
                    }
                    continue;
                }
                /* a collected inner label (definition or goto target) */
                {
                    int found = -1;

                    for (m = 0; m < nlab; m++)
                        if (lab_old[m] == t) {
                            found = m;
                            break;
                        }
                    if (found >= 0) {
                        if (*whale_out_len < *whale_out_cap) {
                            whale_out_num[*whale_out_len] = v;
                            whale_out_tok[(*whale_out_len)++] =
                                lab_new[found];
                        }
                        continue;
                    }
                }
                if (*whale_out_len < *whale_out_cap) {
                    whale_out_num[*whale_out_len] = v;
                    whale_out_tok[(*whale_out_len)++] = t;
                }
            }
        }
    }
    return 1;
}

/* General 4x unrolling of a recognised counted loop.

   `whale_loop_unroll` above expands a loop whose trip count is a compile-time
   constant <= 8. That leaves every hot `for (i = 0; i < n; i++)` alone, which
   is the shape the benchmarks are made of. This expands those four iterations
   at a time.

   Shape (from whale_loop_int_of, which already proved it): `g = 0` before the
   head, `g < K` as the head test with K a literal or an argument, `inc_loc g`
   at the back edge and no other write to g, no call in the body, and no edge
   leaving the body except the head test.

   Emitted:

       Lhead:  <head flush>                    (runs once, as before)
               if (!(g < (K - 3))) goto Ltail;  <- four at a time
               body body body body
               goto Lhead;
       Ltail:  if (!(g < K)) goto Lexit;        <- the original test, verbatim
               body
               goto Ltail;

   No increment statement is rewritten: each body copy runs the original
   `g = g + 1` (or `I<g> = I<g> + 1`), so four copies advance g by exactly
   four and the tail advances it by one. The tail reuses the original test
   tokens unchanged, so `Lexit` still names the same bytecode position.

   `g < K - 3` is the right remainder test for every K, not just integers: it
   asks for four more iterations, and when fewer remain the tail finishes them
   one at a time. For NaN it is false, exactly like the original test; for
   infinity both loop forever. The subtraction is one instruction per four
   iterations.

   Body labels are renamed per copy (a fresh prefix, `Ru<seq>_<k>`) so the
   copies cannot collide. Anything unexpected - a goto to Lexit, a goto to a
   label that is not an inner one, a body too large to replicate - bails to 0
   and the loop is emitted exactly as before, so this can only cost compile
   time, never correctness. */
static unsigned whale_unroll4_seq;

/* Push what the wt()/wk() helpers built into the current output and drop it
   from the fold sink again. The sink is a fixed-size workspace shared by the
   whole function; leaving the tokens there would grow it by every loop header
   this pass rewrites. */
static void unroll_emit(int mark)
{
    fold_commit(mark);
    JS_WhaleTokSinkTruncate(mark);
}

static int whale_loop_unroll4(WhaleLoop *l, const WhaleIntLoop *ir)
{
    int head, n, i, j;
    int headid, exitid;
    int if_start = -1, cond_end = -1, back_start = -1;
    int body_start, body_end, body_len;
    int g_int;
    unsigned seq;
    char nm[48], tailname[48];

    if (!ir->ok || ir->g < 0 || ir->exitp < 0)
        return 0;
    if (getenv("WHALE_NO_UNROLL4"))
        return 0;
    head = l->head_pos;
    if (head < 0)
        return 0;
    n = l->len;
    if (n <= 0 || n > WHALE_UNROLL_MAX)
        return 0;
    snprintf(nm, sizeof(nm), "L%d", head);
    headid = JS_WhaleTokIdent(nm);
    snprintf(nm, sizeof(nm), "L%d", ir->exitp);
    exitid = JS_WhaleTokIdent(nm);
    /* [0] must be the head label `Lhead:` */
    if (n < 2 || l->tok[0] != headid || l->tok[1] != ':')
        return 0;
    /* the head test is the first `if` at the top of the body */
    for (i = 2; i < n; i++) {
        if (JS_WhaleTokIsKw(l->tok[i], JS_WK_IF)) {
            int k = i;

            while (k < n && l->tok[k] != ';')
                k++;
            if (k >= n)
                return 0;
            if_start = i;
            cond_end = k + 1;
            break;
        }
    }
    if (if_start < 0)
        return 0;
    /* The head must be exactly `Lhead: if (..) goto Lexit;` - no flush stores
       between the label and the test. A flush store carries a value that can
       change per iteration (it materialises a deferred local at the head join),
       so running it once per four iterations instead of once per iteration
       would change the meaning of the loop. Refusing those keeps this pass
       limited to the shape every hot counted loop actually has. */
    if (if_start != 2)
        return 0;
    body_start = cond_end;
    /* the back edge is exactly the last statement */
    if (n - 3 >= body_start && l->tok[n - 1] == ';' &&
        l->tok[n - 2] == headid &&
        JS_WhaleTokIsKw(l->tok[n - 3], JS_WK_GOTO))
        back_start = n - 3;
    if (back_start < 0)
        return 0;
    body_end = back_start;
    body_len = body_end - body_start;
    if (body_len <= 0)
        return 0;
    /* Five copies go out (four unrolled + one tail), plus the head flush and
       the two tests. Check the whole budget up front: every emission below
       writes straight into the output, so bailing halfway would leave half a
       loop behind (loop_end would then append the original body as well). */
    if (body_len > 900)
        return 0;
    if (body_len * 5 + (if_start - 2) + 160 > *whale_out_cap - *whale_out_len)
        return 0;

    /* The body must be label-free and goto-free, so the four copies need no
       renaming at all. That is a real restriction, not a convenience:
       - a `goto` needs its target renamed per copy, and any target outside
         the body would mean the loop has an exit this pass does not model;
       - a ':' is not necessarily a label. `cond ? 1 : 0` puts a `:` in the
         body, and the constant before it would be mistaken for a label name -
         which is exactly how an earlier version renamed the literal 0 inside
         `i & 255` and produced `i & Ru1_0_0` (bitops then failed to compile
         and fell back to the interpreter). Branch-free bodies are the hot
         counted loops anyway: rotate-style state machines and accumulator
         chains. */
    for (j = body_start; j < body_end; j++) {
        if (l->tok[j] == ':' || JS_WhaleTokIsKw(l->tok[j], JS_WK_GOTO))
            return 0;
    }

    /* Which name does the body use for the induction variable? The mirror
       decision was made in pass 1 and the body was emitted with it, so the
       new test has to agree - mixing I<g> and L<g> would compare the counter
       against a stale copy. */
    g_int = whale_int_ok && ir->g < WHALE_JIT_MAX_SLOTS && whale_int_mirror[ir->g];

    seq = ++whale_unroll4_seq;
    snprintf(tailname, sizeof(tailname), "Ru%u", seq);

    /* The wt()/wk()/wt_slot() helpers push into the fold sink, not into the
       output; fold_commit is what moves them across. Everything that goes out
       through the helpers is wrapped in mark/commit, everything else is copied
       straight into whale_out_* (the same split whale_loop_unroll uses). */
    {
        int hm = fold_mark();

        JS_WhaleTokPush(headid, 0);
        wt(':');
        unroll_emit(hm);
    }
    /* head flush stores: pre-loop values, emitted once (as the constant-trip
       unroller does) */
    for (j = 2; j < if_start && *whale_out_len < *whale_out_cap; j++) {
        whale_out_num[*whale_out_len] = l->num[j];
        whale_out_tok[(*whale_out_len)++] = l->tok[j];
    }
    /* if (!((g) < (K - 3))) goto Ltail;
       The extra pair around the comparison is load-bearing: `!(g) < x`
       parses as `(!g) < x`, which is a different (and wrong) test. */
    {
        int hm = fold_mark();

        wk(JS_WK_IF); wt('('); wt('!'); wt('('); wt('(');
        if (g_int)
            wt_slot("I", ir->g);
        else
            wt_slot("L", ir->g);
        wt(')'); wt_op(JS_OP_LT); wt('(');
        if (ir->k_is_arg) {
            wt_slot("A", ir->k_arg); wt('-'); wt_int(3);
        } else {
            wt_int((int)ir->k - 3);
        }
        wt(')'); wt(')'); wt(')');
        wk(JS_WK_GOTO); wt_id(tailname); wt(';');
        unroll_emit(hm);
    }

    if (whale_dbg_env("WHALE_UNROLL_DBG"))
        fprintf(stderr, "[unroll4] head=%d g=%d k=%g arg=%d bodylen=%d\n",
                head, ir->g, ir->k, ir->k_is_arg, body_len);

    /* four copies of the body; label-free by the check above, so no renaming */
    for (i = 0; i < 4; i++) {
        for (j = body_start; j < body_end; j++) {
            whale_out_num[*whale_out_len] = l->num[j];
            whale_out_tok[(*whale_out_len)++] = l->tok[j];
        }
    }
    /* back edge of the unrolled loop */
    {
        int hm = fold_mark();

        wk(JS_WK_GOTO); JS_WhaleTokPush(headid, 0); wt(';');
        unroll_emit(hm);
    }

    /* tail: the original test verbatim, one copy of the body, loop back here */
    {
        int hm = fold_mark();

        wt_id(tailname); wt(':');
        unroll_emit(hm);
    }
    for (j = if_start; j < cond_end && *whale_out_len < *whale_out_cap; j++) {
        whale_out_num[*whale_out_len] = l->num[j];
        whale_out_tok[(*whale_out_len)++] = l->tok[j];
    }
    for (j = body_start; j < body_end; j++) {
        whale_out_num[*whale_out_len] = l->num[j];
        whale_out_tok[(*whale_out_len)++] = l->tok[j];
    }
    {
        int hm = fold_mark();

        wk(JS_WK_GOTO); wt_id(tailname); wt(';');
        unroll_emit(hm);
    }
    return 1;
}

/* Replace `for (g = C0; g <= K / g < K; g++) arr[g] = C` over a Uint8Array
   with one memset call. Returns 1 when the body was consumed.

   The TAU8 slot is confirmed from the body tokens themselves: exactly one
   `JS_WhaleTAU8Ptr(ctx, os, &on[os])` resolve and exactly one byte store
   through `_ws.op[os]`, both naming the same slot, and no other helper call
   or store in the body. The pass-1 scan only proved the loop skeleton
   (`ms`); the array's identity comes from here, where the slot numbers are
   real. Anything unexpected bails to 0 and the loop is emitted as before.

   Emitted shape (all run once, in order): the base resolve (copied from the
   body, so the cache protocol is unchanged), a length guard
   (`K+1 > len` deopts - memset must not run past the buffer), the memset
   itself over `[C0, K]`, and the induction variable's exit value. Types are
   uniform by construction (entry unboxing + deopt on any non-number), so no
   per-element guard is needed - that is what the signature-versioned
   compilation buys. */
static int whale_loop_memset_emit(WhaleLoop *l, const WhaleMemsetLoop *ms)
{
    int n, i, os = -1, stores = 0, calls = 0;
    int tauptr_id, ws_id, op_id, oi_id, on_id;
    int head;

    if (!ms || ms->g < 0 || ms->exitp < 0)
        return 0;
    if (ms->c < 0 || ms->c > 255 || ms->c != (double)(int)ms->c)
        return 0;
    if (!ms->k_is_arg) {
        double trips = ms->le ? ms->k - ms->c0 + 1 : ms->k - ms->c0;

        if (trips < 1 || trips > 2147483647.0)
            return 0;
    }
    /* Compile-time guard: memset length is bounded by the array, but refuse
       absurd trips outright (a hostile literal bound must not hang the
       compiler in the length arithmetic). */
    if (!ms->k_is_arg && ms->k > 1073741824.0)
        return 0;
    head = l->head_pos;
    if (head < 0)
        return 0;
    n = l->len;
    if (n <= 0 || n > WHALE_UNROLL_MAX)
        return 0;
    tauptr_id = JS_WhaleTokIdent("JS_WhaleTAU8Ptr");
    ws_id = JS_WhaleTokIdent("_wsc");
    op_id = JS_WhaleTokIdent("op");
    oi_id = JS_WhaleTokIdent("oi");
    on_id = JS_WhaleTokIdent("on");
    /* one resolve, one byte store through the same slot, nothing else that
       calls out or stores */
    for (i = 0; i < n; i++) {
        int t = l->tok[i];

        if (t == tauptr_id) {
            /* `JS_WhaleTAU8Ptr(ctx, os, &on[os])`: os is the CINT after ctx */
            int j = i + 1, depth = 0, slot = -1;

            if (j >= n || l->tok[j] != '(')
                return 0;
            j++;
            /* skip `ctx` */
            while (j < n && l->tok[j] != ',' && l->tok[j] != ')')
                j++;
            if (j >= n || l->tok[j] != ',')
                return 0;
            j++;
            if (j < n && l->tok[j] == JS_WhaleTokCInt()) {
                slot = (int)l->num[j];
                j++;
            } else {
                return 0;
            }
            if (slot < 0 || slot >= WHALE_OBJ_SLOTS)
                return 0;
            if (os < 0)
                os = slot;
            else if (os != slot)
                return 0;
            calls++;
            continue;
        }
        /* byte store `_ws.op[os][..] = ..`: `_ws . op [ os ] [`. The base
           resolve (`_ws.op[os] = ..`, single bracket) must not match - demand
           the second `[`. */
        if (t == ws_id && i + 6 < n && l->tok[i + 1] == '.' &&
            l->tok[i + 2] == op_id && l->tok[i + 3] == '[' &&
            l->tok[i + 4] == JS_WhaleTokCInt() && l->tok[i + 5] == ']' &&
            l->tok[i + 6] == '[') {
            int s2 = (int)l->num[i + 4];

            if (s2 < 0 || s2 >= WHALE_OBJ_SLOTS)
                return 0;
            if (os < 0)
                os = s2;
            else if (os != s2)
                return 0;
            stores++;
            continue;
        }
        /* any other call-looking `ident (` is foreign: an identifier
           directly followed by `(`. Punctuation and single-char operators
           live below 256 and never match; keywords are excluded by table;
           what remains is a real ident call, and the only one this shape
           allows is the resolve above. */
        if (t >= 0 && i + 1 < n && l->tok[i + 1] == '(') {
            int w, iskw = 0;

            if (t == tauptr_id)
                continue;
            if (t < 256)
                continue;
            for (w = 0; w < 28; w++) {
                if (JS_WhaleTokIsKw(t, w)) {
                    iskw = 1;
                    break;
                }
            }
            if (iskw)
                continue;
            return 0;
        }
    }
    if (os < 0 || stores != 1 || calls < 1)
        return 0;
    (void)oi_id;
    (void)on_id;
    {
        int fm = fold_mark();
        char lgname[32];

        /* base resolve, copied from the body's own protocol */
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("oi", os); wt(')'); wt('{');
        wt_arr("op", os); wt('='); wt('('); wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt(')');
        wt_id("JS_WhaleTAU8Ptr"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("on", os); wt(')'); wt(';');
        wt_arr("oi", os); wt('='); wt_int(1); wt(';'); wt('}');
        /* length guard: the bound must fit the buffer (`<=K` needs K+1 <=
           len, `<K` needs K <= len). A parameter bound is read from An[]. */
        wk(JS_WK_IF); wt('('); wt('(');
        if (ms->k_is_arg) {
            wt_id("An"); wt('['); wt_int(ms->k_arg); wt(']');
        } else {
            wt_num(ms->k);
        }
        if (ms->le)
            wt('+'); wt_int(1);
        wt(')'); wt_op(JS_OP_GT); wt_arr("on", os); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        /* zero/negative length skips the store (exactly what zero trips do);
           the exit value below still runs. */
        wk(JS_WK_IF); wt('('); wt('(');
        if (ms->k_is_arg) {
            wt_id("An"); wt('['); wt_int(ms->k_arg); wt(']');
        } else {
            wt_num(ms->k);
        }
        wt('-'); wt_num(ms->c0); wt('+'); wt_int(ms->le ? 1 : 0); wt(')');
        wt_op(JS_OP_GT); wt_int(0); wt(')'); wt('{');
        /* the memset itself over [C0, K] (`<=` stores K-C0+1 bytes,
           `<` stores K-C0) */
        wt_id("memset"); wt('('); wt_arr("op", os); wt('+'); wt_int((int)ms->c0); wt(',');
        wt_int((int)ms->c); wt(','); wt('('); wk(JS_WK_UNSIGNED); wk(JS_WK_LONG); wk(JS_WK_LONG); wt(')');
        wt('(');
        if (ms->k_is_arg) {
            wt_id("An"); wt('['); wt_int(ms->k_arg); wt(']');
        } else {
            wt_num(ms->k);
        }
        wt('-'); wt_num(ms->c0); wt('+'); wt_int(ms->le ? 1 : 0); wt(')'); wt(')');
        wt(';');
        wt('}');
        /* induction exit value (`<=` leaves g at K+1, `<` at K) */
        snprintf(lgname, sizeof(lgname), "L%d", ms->g);
        wt_id(lgname); wt('=');
        if (ms->le) {
            wt('(');
            if (ms->k_is_arg) {
                wt_id("An"); wt('['); wt_int(ms->k_arg); wt(']');
            } else {
                wt_num(ms->k);
            }
            wt('+'); wt_int(1); wt(')');
        } else {
            if (ms->k_is_arg) {
                wt_id("An"); wt('['); wt_int(ms->k_arg); wt(']');
            } else {
                wt_num(ms->k);
            }
        }
        wt(';');
        fold_commit(fm);
    }
    return 1;
}

/* Replace `for (g = C0; g <= K; g++) if (arr[g]) acc++` over a Uint8Array
   with one nonzero-count call. Returns 1 when the body was consumed.

   Confirmation mirrors the memset emitter: exactly one `JS_WhaleTAU8Ptr`
   resolve and one `_ws.op[os][..]` read through the same slot, no other
   helper call. (Read or write share the token shape; which one it is was
   decided by the pass-1 scan.) The accumulator is materialised first (its
   pending increment would otherwise never be stored), then `acc = acc +
   CountNZ(slot, C0, K)`. A zero/negative trip skips the call and only sets
   the exit values - exactly what zero trips do. */
static int whale_loop_count_emit(WhaleLoop *l, const WhaleCountLoop *cs)
{
    int n, i, os = -1, reads = 0, calls = 0;
    int tauptr_id, ws_id, op_id, oi_id, on_id;
    int head;

    if (!cs || !cs->ok || cs->g < 0 || cs->acc < 0 || cs->exitp < 0)
        return 0;
    head = l->head_pos;
    if (head < 0)
        return 0;
    n = l->len;
    if (n <= 0 || n > WHALE_UNROLL_MAX)
        return 0;
    tauptr_id = JS_WhaleTokIdent("JS_WhaleTAU8Ptr");
    ws_id = JS_WhaleTokIdent("_wsc");
    op_id = JS_WhaleTokIdent("op");
    oi_id = JS_WhaleTokIdent("oi");
    on_id = JS_WhaleTokIdent("on");
    for (i = 0; i < n; i++) {
        int t = l->tok[i];

        if (t == tauptr_id) {
            int j = i + 1, slot = -1;

            if (j >= n || l->tok[j] != '(')
                return 0;
            j++;
            while (j < n && l->tok[j] != ',' && l->tok[j] != ')')
                j++;
            if (j >= n || l->tok[j] != ',')
                return 0;
            j++;
            if (j < n && l->tok[j] == JS_WhaleTokCInt()) {
                slot = (int)l->num[j];
                j++;
            } else {
                return 0;
            }
            if (slot < 0 || slot >= WHALE_OBJ_SLOTS)
                return 0;
            if (os < 0)
                os = slot;
            else if (os != slot)
                return 0;
            calls++;
            continue;
        }
        if (t == ws_id && i + 6 < n && l->tok[i + 1] == '.' &&
            l->tok[i + 2] == op_id && l->tok[i + 3] == '[' &&
            l->tok[i + 4] == JS_WhaleTokCInt() && l->tok[i + 5] == ']' &&
            l->tok[i + 6] == '[') {
            int s2 = (int)l->num[i + 4];

            if (s2 < 0 || s2 >= WHALE_OBJ_SLOTS)
                return 0;
            if (os < 0)
                os = s2;
            else if (os != s2)
                return 0;
            reads++;
            continue;
        }
        if (t >= 0 && i + 1 < n && l->tok[i + 1] == '(') {
            int w, iskw = 0;

            if (t == tauptr_id)
                continue;
            if (t < 256)
                continue;
            for (w = 0; w < 28; w++) {
                if (JS_WhaleTokIsKw(t, w)) {
                    iskw = 1;
                    break;
                }
            }
            if (iskw)
                continue;
            return 0;
        }
    }
    if (os < 0 || reads < 1 || calls < 1)
        return 0;
    (void)oi_id;
    (void)on_id;
    {
        int fm = fold_mark();
        char lgname[32];
        char laname[32];

        local_materialize(cs->acc);
        snprintf(laname, sizeof(laname), "L%d", cs->acc);
        /* base resolve, copied from the body's own protocol */
        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("oi", os); wt(')'); wt('{');
        wt_arr("op", os); wt('='); wt('('); wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt(')');
        wt_id("JS_WhaleTAU8Ptr"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("on", os); wt(')'); wt(';');
        wt_arr("oi", os); wt('='); wt_int(1); wt(';'); wt('}');
        /* length guard: the bound must fit the buffer */
        wk(JS_WK_IF); wt('('); wt('(');
        if (cs->k_is_arg) {
            wt_id("An"); wt('['); wt_int(cs->k_arg); wt(']');
        } else {
            wt_num(cs->k);
        }
        if (cs->le)
            wt('+'); wt_int(1);
        wt(')'); wt_op(JS_OP_GT); wt_arr("on", os); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        /* zero/negative trip skips the call; the exit values still run */
        wk(JS_WK_IF); wt('('); wt('(');
        if (cs->k_is_arg) {
            wt_id("An"); wt('['); wt_int(cs->k_arg); wt(']');
        } else {
            wt_num(cs->k);
        }
        wt('-'); wt_num(cs->c0); wt('+'); wt_int(cs->le ? 1 : 0); wt(')');
        wt_op(JS_OP_GT); wt_int(0); wt(')'); wt('{');
        /* acc = acc + CountNZ(slot, C0, K) */
        wt_id(laname); wt('='); wt_id(laname); wt('+');
        wt_id("JS_WhaleTAU8CountNZ"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(',');
        wt_num(cs->c0); wt(',');
        if (cs->k_is_arg) {
            wt_id("An"); wt('['); wt_int(cs->k_arg); wt(']');
        } else {
            wt_num(cs->k);
        }
        wt(')'); wt(';');
        wt('}');
        /* induction exit value */
        snprintf(lgname, sizeof(lgname), "L%d", cs->g);
        wt_id(lgname); wt('=');
        if (cs->le) {
            wt('(');
            if (cs->k_is_arg) {
                wt_id("An"); wt('['); wt_int(cs->k_arg); wt(']');
            } else {
                wt_num(cs->k);
            }
            wt('+'); wt_int(1); wt(')');
        } else {
            if (cs->k_is_arg) {
                wt_id("An"); wt('['); wt_int(cs->k_arg); wt(']');
            } else {
                wt_num(cs->k);
            }
        }
        wt(';');
        fold_commit(fm);
    }
    return 1;
}

/* Force slot k into a variable (`v<k> = <expr>;`) and commit it. Only needed
   where a value has to survive a basic-block boundary or a jump. */
static void fold_materialize(int k)
{
    int mark;

    if (whale_vmat[k])
        return;
    /* k < 0 used to index before whale_vexpr[] and corrupt the heap (see the
       stack-depth guard in whale_jit_gen). Refuse it here too: the function is
       called from operand-specific sites that cannot all know the stack depth
       is sane. */
    if (k < 0 || k >= WHALE_STACK_SLOTS)
        return;
    /* Take a fresh name: whatever inlined this slot beforehand recorded the old
       name as a token, and rewriting that variable would silently change those
       references. The prologue declares stack_size + WHALE_VSER_MAX variables,
       so this cannot run out for any function seen so far.
       ELS: inside a single call-free loop the name is a pinned register local
       (_wv<n>) rather than a state-block slot - the value is recomputed per
       trip and re-read, so keeping it in xmm pays every iteration. Outside
       that shape the block slot is fine (written once, read rarely; nested
       loops fight over the 4-deep pool). Conditions match the prologue
       declaration gate exactly (including loop_count == 1: without it a
       nested loop's outer remainder would name an undeclared _wv after an
       inner loop_end() dropped the depth back to 1). */
    if (!whale_loop_has_call && whale_loop_depth == 1 &&
        whale_emit_loop_count == 1 && whale_vpin_next < WHALE_VPIN_MAX &&
        whale_vserial < WHALE_VSER_MAX) {
        whale_vname[k] = WHALE_VPIN_BASE + whale_vpin_next++;
    } else {
        whale_vname[k] = whale_vserial++;
        /* `vserial` names `v[]` slots, and only the first stack_size +
           WHALE_VSER_MAX of them exist: the prologue declares exactly that
           many, and whale_step_emit() refuses past it too. A materialisation
           that gets here is one the step path never saw - a plain store in a
           body with no refused opcode - so the bound has to be checked here as
           well. Refuse the function; the interpreter runs it.

           (The pin branch above needs no check: _wv0..7 are declared whenever
           the gate that hands them out is open, and whale_vpin_next is capped
           by WHALE_VPIN_MAX.)

           The direct emitter's takeover skips this: its core is machine code
           with no `_wsv` behind it, so a name past the C tail costs nothing.
           That is the whole point of routing a large function there. */
        if (!whale_core_is_native &&
            whale_vname[k] >= whale_gen_stack_size + WHALE_INLINE_EXTRA +
                              WHALE_VTAIL(whale_gen_len)) {
            if (whale_dbg_env("WHALE_JIT_DUMP"))
                fprintf(stderr, "[names] k=%d name=%d limit=%d (stack=%d vtail=%d)\n",
                        k, whale_vname[k],
                        whale_gen_stack_size + WHALE_INLINE_EXTRA +
                            WHALE_VTAIL(whale_gen_len),
                        whale_gen_stack_size, WHALE_VTAIL(whale_gen_len));
            whale_vname[k] = 0;
            whale_gen_too_many_names = 1;
            return;
        }
    }
    mark = fold_mark();
    /* comma-fused via output-tail rewrite (see above): continuing pops the
       open statement's `;` and joins with `,`; otherwise close first and
       start a fresh statement. WHALE_NO_COMMA restores the old
       immediate-`;` behaviour exactly (each store its own statement). */
    if (getenv("WHALE_NO_COMMA")) {
        whale_comma_close();
        wt_vname(whale_vname[k]); wt('=');
        fold_inline(k);
        wt(';');
        fold_commit(mark);
        whale_vmat[k] = 1;
        return;
    }
    int founded;

    if (!whale_comma_continue()) {
        whale_comma_close();
        whale_comma_out = whale_out_tok;
        whale_comma_base = *whale_out_len;
        founded = 1;
    } else {
        founded = 0;
    }
    wt_vname(whale_vname[k]); wt('=');
    fold_inline(k);
    wt(';');
    fold_commit(mark);
    /* the open statement now spans [base, out_len): continuation rewrites it. */
    whale_comma_open = 1;
    whale_comma_len = *whale_out_len - whale_comma_base;
    /* Loop-invariant hoisting: the value is the same on every iteration, so
       compute it once before the loop instead of on every trip. The statement
       goes to the enclosing output (which sits right before the loop-head
       label - the label itself lives inside the body buffer), and later reads
       inline the variable as usual. Only stack temporaries (_ws.v<n>): locals
       are loop-carried by definition here, and the AND in the binop emitters
       already refused anything with a variable leaf. */
    if (whale_loop_depth > 0 && whale_vexpr[k].inv) {
        int *save_tok = whale_out_tok;
        double *save_num = whale_out_num;
        int *save_len = whale_out_len;
        int hlen = *whale_out_len - whale_comma_base;
        int i;

        /* hoisted statements leave the comma sequence: the store is already
           committed above, so move its output tokens to the enclosing output
           (which sits right before the loop-head label) instead of
           re-committing from the sink (that re-emitted the open segment).
           Only a statement this store founded travels: a continued store may
           join an older chain whose earlier segments are variant, and moving
           those out of the loop would repeat the first trip's values. */
        if (!founded) {
            /* joined an older statement: leave the chain in place. */
            whale_vmat[k] = 1;
            return;
        }
        whale_comma_close();

        if (whale_loop_depth - 1 == 0) {
            whale_out_tok = go_tok;
            whale_out_num = go_num;
            whale_out_len = &go_len;
            whale_out_cap = &go_cap;
    whale_out_owner = 0;
        } else {
            WhaleLoop *outer = &whale_loops[whale_loop_depth - 2];

            whale_out_tok = outer->tok;
            whale_out_num = outer->num;
            whale_out_len = &outer->len;
        }
        for (i = 0; i < hlen && *whale_out_len < *whale_out_cap; i++) {
            whale_out_num[*whale_out_len] = save_num[whale_comma_base + i];
            whale_out_tok[(*whale_out_len)++] = save_tok[whale_comma_base + i];
        }
        *save_len = whale_comma_base;
        whale_out_tok = save_tok;
        whale_out_num = save_num;
        whale_out_len = save_len;
    }
    whale_vmat[k] = 1;
}

/* Force every live stack slot below `n` that is still a *pending expression*
   into a canonical variable before an edge leaves the current basic block.

   A pending expression lives in the fold sink, and the branch's own commit
   drains it - so a value that reaches a join as a pending expression is gone by
   the time the join materialises it. That is how `a && b` returned an
   uninitialised slot (props_diff counted 19998 instead of 19999) and how
   `c ? a + 1 : b + 2` stored into a local returned the false arm for both
   conditions.

   Naming it canonically (one variable per slot, in the spare tail of _wsv) is
   what lets the two edges agree: fold_materialize hands out a fresh name every
   time, so the edge that jumps and the edge that falls through into the join
   would otherwise store to different variables and the join would read the one
   its own edge wrote. A slot that is *already* materialised is left alone -
   both edges already read that same name, and renaming it was a copy per trip
   (sieve 65 -> 79ms). Slots that carry a value (object, array, struct) have no
   expression and are skipped. */
/* When local_materialize(d) turns a pending range into `L<d> = <range>`, a
   *stack slot* that holds the same range is now stale: the value lives in
   L<d>, and re-emitting the range recomputes the whole statement. That is the
   `var v = <expr>; if (v < lo)` shape, where the statement and the test each
   carried a full copy of `<expr>` (minmax: 16M times).

   These two record the last range materialised and the local it went into, so
   the operand emitter can name the variable instead. One entry is enough: a
   fused compare only ever looks at the operands of the statement that just
   ended, and a flush runs immediately before it. */
static int whale_mat_off = -1;
static int whale_mat_len = 0;
static int whale_mat_loc = -1;
/* The same, recorded by a deferred `set_loc`: the value is on the stack *and*
   is the local's pending expression, so the stack slot may name the local. */
static int whale_setloc_off = -1;
static int whale_setloc_len = 0;
static int whale_setloc_loc = -1;

/* Local whose value slot k already holds, or -1.

   Set where a stack slot is known to duplicate a local (`set_loc` leaves the
   value on the stack *and* records it as the local's pending expression), and
   where the flush has just written a range into a local. The fused compare
   reads it so the operand names `L<idx>` instead of re-emitting the tokens -
   `var v = <expr>; if (v < lo)` otherwise computes `<expr>` twice. */
static int whale_slot_local[WHALE_STACK_SLOTS];   /* -1 = none; zeroed to 0 is
                                                     wrong, see whale_jit_gen */
/* The token range that mapping was recorded for. A local can be written again
   later, so the mapping alone is not proof that the slot still equals the
   local - the slot's range has to be the very one the set_loc recorded. */
static int whale_slot_local_off[WHALE_STACK_SLOTS];
static int whale_slot_local_len[WHALE_STACK_SLOTS];

/* Local whose variable holds exactly the range [off, off+len), or -1. */
static int whale_range_local(int off, int len)
{
    if (len <= 0)
        return -1;
    if (whale_mat_loc >= 0 && off == whale_mat_off && len == whale_mat_len)
        return whale_mat_loc;
    return -1;
}

static void fold_materialize_live(int n, const whale_ty_t *cur, int var_count)
{
    int k;

    for (k = 0; k < n && k < WHALE_JIT_MAX_SLOTS; k++) {
        whale_ty_t tk = cur[var_count + k];
        int canon = WHALE_CANON_BASE + k;
        int mark;

        if (WHALE_IS_SLOT(tk) || WHALE_IS_STRUCT(tk))
            continue;
        if (whale_vmat[k]) {
            /* Already a real variable - but the join reads the *canonical*
               one, and a field read / call result materialises into a fresh
               serial name. Leaving it there loses the edge's value: in
               `c ? 1 : o.s` the true edge wrote the canonical slot and the
               false edge's `get_field` wrote _wsv[0], so the join read
               _wsv[0] and the true path answered 1 instead of 2. The copy is
               emitted on the edge that owns the name (the fall-through edge
               here, the jump edge before its goto), so both paths end in the
               same variable. */
            if (whale_vname[k] == canon)
                continue;
            mark = fold_mark();
            whale_comma_close();
            wt_vname(canon); wt('='); wt_vname(whale_vname[k]); wt(';');
            fold_commit(mark);
            whale_vname[k] = canon;
            continue;
        }
        if (whale_vexpr[k].len == 0)
            continue;                   /* nothing to carry */
        mark = fold_mark();
        whale_comma_close();
        wt_vname(canon); wt('='); fold_inline(k); wt(';');
        fold_commit(mark);
        whale_vname[k] = canon;
        whale_vmat[k] = 1;
    }
}

/* ---- deferred locals -----------------------------------------------------
 * A write to a local inside a basic block does not have to become a store right
 * away. If the value is read once in the same block, keeping it in the
 * expression chain removes a store/load pair; statement count is what dominates
 * here, because TinyCC spills at every statement boundary. The second read, or
 * the end of the block, materialises it into the real variable.
 */

/* Turn the pending expression of local d into a real store. */
static void local_materialize(int d)
{
    WhaleLocal *m = &whale_lmem[d];
    int mark;

    if (!m->live)
        return;
    if (whale_dbg_env("WHALE_MEM_TRACE"))
        fprintf(stderr, "[mat] L%d off=%d len=%d\n", d, m->expr.off, m->expr.len);
    mark = fold_mark();
    /* comma-fused like fold_materialize above (same tail-rewrite rule). */
    if (!getenv("WHALE_NO_COMMA") && whale_comma_continue()) {
        /* joined: `;` popped, `,` pushed - emit `<store> ;` below */
    } else {
        whale_comma_close();
        whale_comma_out = whale_out_tok;
        whale_comma_base = *whale_out_len;
    }
    /* Int-region mirror: inside the loop the pending expression is an int
       expression (mirror stores wrap `(int)`), so it goes to I<d>, not L<d>.
       Storing it to L<d> would leave later in-loop reads loading a stale
       mirror. Outside the loop the exit edge has boxed the mirror already. */
    if (whale_int_ok && d >= 0 && d < WHALE_JIT_MAX_SLOTS &&
        whale_int_mirror[d] && whale_int_in)
        wt_slot("I", d);
    else
        wt_slot("L", d);
    wt('=');
    fold_inline_expr(&m->expr);
    wt(';');
    fold_commit(mark);
    whale_comma_open = 1;
    whale_comma_len = *whale_out_len - whale_comma_base;
    /* Remember which range now lives in this variable, so a stack slot still
       holding the same range can name the variable instead of recomputing it
       (see whale_range_local). The mirror case stores into I<d>, so the range
       is not in L<d> and the record is skipped. */
    if (whale_int_ok && d >= 0 && d < WHALE_JIT_MAX_SLOTS &&
        whale_int_mirror[d] && whale_int_in) {
        whale_mat_loc = -1;
    } else {
        whale_mat_off = m->expr.off;
        whale_mat_len = m->expr.len;
        whale_mat_loc = d;
    }
    m->live = 0;
    m->used = 0;
}

/* Emit the value of local d: the pending expression if there is one, else the
   variable.

   Always inlines, even on a repeat read. Materialising here would be wrong when
   it happens in the middle of building another expression: the store would be
   emitted before the expression that consumes it, turning `a + b` into `a; b`.
   Duplicating the expression is safe because it is pure, and the length ceiling
   in local_set() keeps the duplication bounded. */
static void local_inline(int d)
{
    if (whale_dbg_env("WHALE_MEM_TRACE"))
        fprintf(stderr, "[inl] L%d live=%d\n", d, whale_lmem[d].live);
    if (!whale_lmem[d].live) {
        if (d >= 0 && d < WHALE_JIT_MAX_SLOTS && whale_lo_c[d]) {
            wt_num(whale_lo_cv[d]);
            return;
        }
        /* Int-region mirror: inside the loop the running value is I<d>.
           (A pending expression inlines as-is either way - mirror stores
           already wrap `(int)`.) */
        if (whale_int_ok && d >= 0 && d < WHALE_JIT_MAX_SLOTS &&
            whale_int_mirror[d] && whale_int_in) {
            wt_slot("I", d);
            return;
        }
        wt_slot("L", d);
        return;
    }
    fold_inline_expr(&whale_lmem[d].expr);
}

/* Forget any pending expression for d, without emitting it. Used when every
   live local has to be written out (a basic-block boundary). */
static void local_forget(int d)
{
    whale_lmem[d].live = 0;
    whale_lmem[d].used = 0;
}

/* Whether the pending expression of local d names the variable L<d> itself.
   A self-copy (`L0 = (L0)`, a parser-folded `s * 1`) must not stay deferred:
   every later read then inlines `(L0)` instead of loading the variable, and
   measured on ident that is pure loss (86 -> 120ms+). A `_wv[n]` copy names
   no local, so the short-expression exemption below still applies to it. */
static int local_self_ref(int d)
{
    char lb[32];
    int lid, i;
    WhaleLocal *m = &whale_lmem[d];

    snprintf(lb, sizeof(lb), "L%d", d);
    lid = JS_WhaleTokIdent(lb);
    for (i = 0; i < m->expr.len; i++)
        if (gw_tok[m->expr.off + i] == lid)
            return 1;
    return 0;
}

/* Record the expression just built in the workspace as the pending value of
   local d. Falls back to storing it when it grew too long to duplicate.

   inv is the new pending expression's loop-invariance, decided by the caller:
   a plain copy of the top of the stack keeps that slot's inv, while add_loc /
   inc_loc build on the variable L<d> itself - a loop-carried leaf - so they
   always pass 0. */
static void local_set(int d, int mark, int inv)
{
    WhaleLocal *m = &whale_lmem[d];

    m->expr.off = mark;
    m->expr.len = JS_WhaleTokSinkLen() - mark;
    m->expr.inv = (uint8_t)inv;
    m->live = 1;
    m->used = 0;
    if (whale_dbg_env("WHALE_MEM_TRACE"))
        fprintf(stderr, "[set] L%d off=%d len=%d\n", d, m->expr.off, m->expr.len);
    /* A local read several times inside a loop must not stay deferred: every
       read inlines the whole pending expression, so `v = i & 255` read four
       times becomes four copies of the full conversion chain. The pass-1 heat
       (reads + 2*writes inside loop bodies) names those locals, and storing
       at the write point - a statement boundary, where materialising is safe -
       turns the later reads into variable loads. 3 means at least three reads,
       or a read plus a write: below that the deferred form is shorter.
       Short expressions are exempt: a pending `_wv[n]` copy is 4 tokens, and
       materialising it only adds a pure-copy store (`L0 = (_wv[0])`) per
       statement - the reads that follow load the same value either way. The
       bitops accumulator chain was three such stores per trip. 8 keeps the
       per-read copy at most one short statement; anything longer still
       materialises, and the length ceiling above remains the backstop.
       Self-copies are NOT exempt: `L0 = (L0)` deferred makes every later
       read inline `(L0)` instead of loading the variable, and measured on
       ident that loses 86 -> 120ms+. local_self_ref() above tells the two
       apart (a `_wv[n]` copy names no local). */
    if (m->expr.len > whale_expr_max ||
        (m->expr.len > 8 && !local_self_ref(d) && whale_loop_depth > 0 &&
         d >= 0 && d < WHALE_JIT_MAX_SLOTS && whale_loop_heat[d] >= 3))
        local_materialize(d);
}

/* Materialise every deferred local. Called at a basic-block boundary, where the
   values have to be readable from the variables again. */
static void local_flush_all(int n)
{
    int d;

    /* flush closes any open comma sequence first (a block boundary ends it),
       then materialises (which may open a new one - harmless, the next
       boundary closes it again). */
    whale_comma_close();
    for (d = 0; d < n; d++)
        local_materialize(d);
}

/* Generate + type-check in one pass. Returns 0 when the function is not a
   candidate (unsupported opcode, unknown type, inconsistent jump target). */
/* ---------------------------------------------------------------------------
 * Inlining a callee the generator can see.
 *
 * NOT WIRED UP - none of this ever fires. The recogniser is correct and the
 * pre-scan does record the declaration (verified: "[prescan] pos=0 m=0 ln=0
 * var_count=4"), but the caller's compilation ends before its main loop reads
 * that local, so WHALE_T_FN is never produced and no call site expands. It ends
 * without reporting a bail, which is why it is worth another look. Until then
 * this is inert: 24 perftest cases, checks identical to node.
 *
 * What IS live from this work: a function declaration emits nothing, so a
 * nested unction no longer makes its enclosing body uncompilable (it used to
 * bail at OP_fclosure8).
 *
 * A function declared inside this very body reaches its call sites through a
 * local, and `push_const M; fclosure; put_locN` is what puts it there. That local
 * is a compile-time fact, so the call can be expanded instead of going through
 * the engine - and that is the whole difference: this shape spends ~190ms per
 * 10^6 calls on the crossing alone, while the expanded form runs at node speed.
 *
 * The expansion does not invent a stack. The callee's arguments are the caller's
 * operand slots at arg_base..arg_base+arg_count-1 (already evaluated), its
 * temporaries use the caller's stack above that point, and its result is left in
 * caller slot arg_base (the callee's result slot). Object slots and field-cache
 * entries are shared, which is safe because one linear pass hands them out from
 * the same counters.
 *
 * Returns the type of the inlined result, or -1 if the callee is out of shape.
 * v1 accepts what the front-end helpers actually look like: no locals of its own,
 * straight line, one `return <expression>`.
 * ------------------------------------------------------------------------- */
static int whale_inline_argmap[4];   /* inlined callee's arg k -> caller stack slot */
/* The body's own output. Every statement the body lowers commits on its own,
   and those commits must not interleave with the call site's open fold mark:
   an inner commit lands its tokens in the output before the outer mark's own
   tokens (the guard), and the outer fold_commit then re-copies the whole
   workspace range - body tokens a second time, plus the stray get_arg
   expressions, which are not statements and stop the parser. So the body
   writes into this buffer, appended to the real output only on success. A
   refused body is discarded by dropping the buffer, which is also what makes
   the call site's fallback sound: nothing the body emitted can survive it. */
/* Heap-allocated and grown on demand like go_*: a static array cannot be
   realloc'd, and whale_out_reserve() is what grows whichever buffer
   whale_out_* names. With a fixed array, an inlined body that outgrew the
   caller's capacity made reserve() realloc the static array and repoint go_tok
   at it, so the whole preamble ended up inside the loop body. */
static int whale_inline_len;
static int whale_inline_cap;

/* Speculative var_ref inlining with a body-size gate (see whale_inline_body):
   small callees expand behind an identity guard, heavy ones keep the engine
   fast-call. Correct and fully wired; the gate keeps it profitable. */
static int whale_inline_max = 40;   /* byte-code length; see the gate below */
/* The last literal string the generator pushed: its object slot and its atom.
   A `push_atom_value; ... ; add` whose left operand is still that slot can use
   the constant-atom concatenation cache (see JS_WhaleConcatAtomInt). */
static int whale_last_atom_slot = -1;
static int whale_last_atom = -1;
/* The last literal value the generator parked, when it is a compile-time
   constant a define_field can fold: WHALE_CONST_NULL, WHALE_CONST_ATOM (the
   atom is in whale_const_atom), or NONE for "not a foldable constant". A define
   that consumes the slot clears it, so a stale entry can never be folded into a
   later field. */
#define WHALE_CONST_NONE 0
#define WHALE_CONST_NULL 1
#define WHALE_CONST_ATOM 2
static int whale_const_kind = WHALE_CONST_NONE;
static int whale_const_atom = -1;
static int whale_const_slot = -1;

static int whale_vr_inline_on(void)
{
    return 1;
}

/* The function being compiled. Declared here because the closure-slot
   resolution deep inside the generator needs it to tell a self-reference
   from a call into another function (see the VRFN arm). */
static const JSWhaleFuncInfo *whale_gen_info;
/* The argument slots as the call site saw them. The body evaluates straight into
   the caller's stack above arg_base, so its own pushes and pops rewrite cur[],
   whale_vexpr/whale_vmat/whale_vname and whale_vname for exactly those slots -
   the second get_arg of the same parameter then read the first get_field's NUM
   result as the object's type and refused. Reading the snapshot instead keeps
   every argument the type it arrived with, no matter how far the body got.

   The snapshot is also what a refused body puts back: the call site truncates
   the tokens and falls back to the general call path, which re-reads those same
   slots - un-restored, it would box an object argument as a number. */
static whale_ty_t whale_inline_argt[4];
static WhaleVExpr whale_inline_argexpr[4];
static uint8_t whale_inline_argmat[4];
static int whale_inline_argname[4];
static int whale_inline_nested;      /* one level at a time: see the call site */
/* The caller's stack slot an inlined body left its result in, or -1. The body
   evaluates above the call's argument slots, so this is not the callee slot the
   caller must publish the result in - the call site copies the fold state
   across (see the rtype >= 0 arm). */
static int whale_inline_result = -1;
/* Did this compilation's prologue declare `_wsc.wa`? An inlined body that
   builds a struct writes it, so the inliner has to refuse such a body when the
   caller has no such field - see whale_inline_body. */
static int whale_gen_has_wa;
/* Did this compilation's prologue declare the field cache (`_wsc.fs/fp/fv/fver`)?
   An inlined body that reads or writes a field needs it, and the caller may have
   had no field site of its own - so the inliner has to refuse such a body and
   let the call site take the fast-call path. Emitting anyway made TinyCC reject
   the whole unit (`_wsc` undeclared). */
static int whale_gen_has_field;
/* Did this function's bytecode touch a closure cell (get_var_ref / put_var_ref
   and friends)? The direct emitter's walk accepts closure-cell reads (WN_CREF),
   but a function whose cells can hold anything other than the recursive
   self-reference has failed under it: `jit-fclosure-return.js` returned
   "function" where a number belonged, `jit-many-closures.js` faulted outright,
   and `closure_two` SEGV'd once its outer function started compiling. Until
   those are fixed the emitter is only trusted for functions with no closure
   traffic at all - the shape it was written for. */
static int whale_gen_has_closure;
/* The generator's object-slot and field-cache cursors, shared with the inliner.

   These used to be *two* variables each: a file-scope one the inliner drew from
   and a local of the same name in whale_jit_gen, which shadowed it. The two
   counters then advanced independently, so an inlined object literal and the
   caller's own literal could take the same slot, and - worse - the inliner's
   copy was never reset, so after a couple of dozen compilations in one process
   it stood past WHALE_FIELD_CACHE and every later get_field in an inlined body
   fell back to the per-instruction step path. One counter, reset per compile. */
int whale_objs;
/* High-water mark of whale_objs over one compile. The cursor falls again when a
   stack value that named a slot is dropped (see the reclaim block in
   whale_jit_gen), so the final cursor says nothing about what the emitted code
   needs: a function can park objects in a try body and end with the cursor back
   at 0. The frame is sized from the mark, not the cursor. */
int whale_objs_hi;
int whale_fields;
/* Does this function build an `arguments` object? The parser emits
   OP_special_object with ARGUMENTS / MAPPED_ARGUMENTS for that, and the object
   aliases the frame's arg_buf - so a write to a parameter has to reach arg_buf,
   not just the compiled local. Without one, nothing can observe the frame slot
   and the store is a plain assignment to A<idx>. */
static int whale_uses_arguments;
/* The struct layout an inlined callee's object literal is built with: the
   caller sets it before whale_inline_body and clears it after. The fresh
   window lives here too, because the inlined body's define_field/put_field
   stores and get_field reads go through the same _sdp path as the main
   loop's. Reset at the top of the emit pass. */
int whale_str_atoms[WHALE_ATOM_MAX];
int whale_str_n = 0;
/* The one object slot a laid-out struct is materialised into when it has to
   become a real JSValue - as a call argument, or as an operand of an
   instruction handed to the step path. One slot, not one per materialisation
   site: two sites reaching the same jump target would otherwise carry
   different slot numbers, meet as different types and merge to UNKNOWN, which
   throws the whole function away. File scope because whale_step_emit needs it
   too. */
int whale_str_obj_slot = -1;
/* The layout of EACH laid-out object, not one for the whole function.

   Every object on the frame-column path takes its own range of the column pool:
   two objects with the same field name must not share a column (`var p = {a:1};
   var v = {a:2}` would otherwise write one variable). The atom list they share
   is the function-wide union the pre-scan produced; a column an object never
   assigns keeps its presence flag clear, which is what the flag is for.

   Before this the second object of a function fell back to the heap: measured
   one object with four fields at 3ms against two objects with two fields each at
   38ms, for the same arithmetic. */
#define WHALE_LAYOUT_SLOTS WHALE_CALL_BASE
int whale_slot_base[WHALE_LAYOUT_SLOTS];
int whale_slot_n[WHALE_LAYOUT_SLOTS];
/* Each laid-out object's OWN atom list, in its column order.

   The frame-column path used to give every object the function-wide union of
   observed shapes and then clear the whole union per literal per iteration.
   For `q={a}; p={b,q}; v={c,p}` that union is nine names, so a one-field
   literal still paid nine presence stores and nine zero stores - 55 and 90 per
   trip at four levels of nesting, which measured 1807ms against node's 7ms for
   arithmetic that is identical to the un-nested version (0ms).

   A literal's own define_field set is the honest layout: a column it never
   assigns is one it can never read, so reserving it is pure waste. The atom
   list is per slot, so two objects with different shapes each get exactly the
   columns they use. */
int whale_slot_atoms[WHALE_LAYOUT_SLOTS][WHALE_ATOM_MAX];
int whale_pool_next;
/* Per column, the struct slot whose columns this field refers to, or -1.

   `var p = {a,b}; var v = {c, p: p}` stores a laid-out object into a field of
   another laid-out object. The field cannot hold the columns themselves, and
   materialising `p` into a heap object costs the whole win: measured 1ms for the
   same arithmetic with `p` not stored into `v`, 71ms with it stored.

   Instead the column records which slot `p` lives in, and a read of `v.p`
   yields that slot's struct type - so `v.p.a` resolves to `p`'s column `a`
   directly, still no allocation. The record is compile-time state (the same
   literal build repeats every iteration), which is why the read needs no
   runtime branch. A numeric store to the same column clears it. */
int whale_col_struct[WHALE_ATOM_MAX * 2];
/* Per column, set when the value last stored into it was a comparison result.
   The column is a C double, so it carries the boolean as 0/1; the flag is what
   lets a later hand-off to the engine (`JS_WhaleObjBuild`, ObjDefineBool) box
   it as a JS boolean instead of the number. Cleared on any non-boolean store,
   because the column then really holds a number. */
int whale_col_bool[WHALE_ATOM_MAX * 2];
/* Per column, the object slot holding its value when the field is not a number
   (mode 2 in the sp[] flag), or -1. The slot is a real frame slot, so the
   collector sees the value; a JSValue on the C stack would not be scanned. */
int whale_str_vslot[WHALE_ATOM_MAX * 2];
int whale_str_fresh = -1;
int whale_str_fresh_n = 0;
int whale_str_fresh_atoms[WHALE_ATOM_MAX];
int whale_inline_str_atoms[WHALE_ATOM_MAX];
int whale_inline_str_n = 0;
/* 1 when an inlined factory's object literal may be built as the CALLER's frame
   columns instead of a heap struct. Set by the call site: the caller must have
   no layout of its own yet, must not hand objects back, and must declare the
   column variables (a field-access site in its own body is what does that).
   Then `var v = make(i); s += v.a` costs no allocation at all - the columns are
   the storage and the reads are plain variable loads. A field whose value is not
   a number refuses the whole body (a double column cannot hold an object). */
static int whale_inline_cols_ok = 0;
/* In-place factory fusion at the vr-inline call site: when the callee is a
   same-shape factory (`return { a: o.a, ... }`, result columns == one object
   argument's columns), the call site skips whale_inline_body entirely and
   emits, behind the same VRFN identity guard, a single field-cache store of
   the changed column into the SOURCE object. No StructNew, no call, and no
   copy stores at all: the copied columns already hold the right values, so
   rewriting them would only dirty the columns later reads need. The result
   IS the source slot, so no return copy and no read-write aliasing. A
   proxy/setter receiver fails the column resolve and deopts, which is the
   trigger. State set by the detector, read by the emitter. */
static int whale_fuse_vidx = -1;
static int whale_fuse_argc = 0;
static int whale_fuse_srcslot = -1;
static int whale_fuse_srcarg = -1;   /* which caller argument is the source */
static int whale_fuse_n = 0;
static int whale_fuse_atoms[WHALE_ATOM_MAX];
static int whale_fuse_numk = -1;     /* which caller argument is the update */
static int whale_fuse_upd = -1;      /* which literal column takes the update */

static int whale_str_col(const int *atoms, int n, int atom);
static int whale_slot_col(int os, int atom);
static void whale_slot_register(int os, int base, int n, const int *atoms);
static void wt_col(int k);
static int whale_fuse_probe(const JSWhaleFuncInfo *callee, const uint8_t *cpc,
                            int clen, whale_ty_t *cur, int var_count, int sp,
                            int argc, int vidx);
static int whale_inline_body(const JSWhaleFuncInfo *callee, whale_ty_t *cur,
                             int var_count, int stack_size, int arg_base)
{
    const uint8_t *pc = callee->byte_code;
    int len = callee->byte_code_len;
    /* The body's operand stack starts *above* the caller's arguments, not at
       slot 0. It used to start at 0, which meant every inlined body wrote its
       temporaries over the caller's live stack: `s += inc(i)` inlined inc into
       slots 0 and 1 - the accumulator `s` and the callee slot - and the add
       then read `_wsv[nm] + 1` instead of `s + (i + 1)`. The wrong answer only
       showed up once a function was recompiled into its second reading
       (loop(300000) correct, loop(5) returned 6), which is why it survived. */
    int sbase = arg_base + callee->arg_count;
    int pos, sp, i, ret = -1;
    int saved_argmap[4];
    int saved_objs = whale_objs, saved_fresh = whale_str_fresh;
    int saved_vserial = whale_vserial;
    int saved_cols = whale_str_n;   /* the caller's own layout, restored on refusal */
    int *saved_out_tok = whale_out_tok;
    double *saved_out_num = whale_out_num;
    int *saved_out_len = whale_out_len;
    int *saved_out_cap = whale_out_cap;
    int saved_out_owner = whale_out_owner;
    /* A factory inlined into a caller with no layout of its own: build its object
       as this function's frame columns (see whale_inline_cols_ok). The layout is
       then the union of this callee's define_field names. */
    int inline_cols = whale_inline_cols_ok && whale_str_n == 0 &&
                      whale_inline_str_n > 0;
    if (callee->var_count != 0)
        return -1;                      /* locals would need slot remapping */
    if (callee->arg_count > 4)
        return -1;
    /* A generator / async body is a suspension state machine: its bytecode jumps
       into the middle of itself on resume and holds the state in the frame. The
       entry path already refuses to compile such a function (see the is_normal
       scan in whale_jit_gen), but the inliner had no such gate - so
       `for (const v of gen())` inlined the generator body, took its `yield` as
       an ordinary value and returned a number where the call returns an
       iterator. The loop then iterated NaN. */
    if (!callee->is_normal)
        return -1;
    /* The body's temporaries live above the arguments, in the caller's stack. */
    if (sbase < 0 || sbase + callee->stack_size > stack_size + WHALE_INLINE_EXTRA)
        return -1;
    sp = sbase;
    /* Body-size gate: a heavy body costs more inlined (every statement through
       memory under TCC) than the ~50ns call it replaces. Only tiny bodies
       inline; refused bodies fall back to the fast call.

       The ceiling depends on the shape. A factory whose body is one object
       literal (`createElement`, 20 bytes) is pure win once inlined: the struct
       lands in the caller's frame columns and the call disappears entirely,
       while the fast call still assembles a frame per iteration. A body of
       several independent statements starts to lose instead, because every
       statement is a TinyCC spill boundary. 40 covers a factory with ~5 fields;
       WHALE_INLINE_MAX sweeps it for measurement. */
    if (len > whale_inline_max)
        return -1;
    /* Statements the body lowers go to its own buffer (see its declaration);
       the switch also covers a body inside a loop body, where the enclosing
       output is the loop's buffer. */
    if (!whale_inline_tok) {
        whale_inline_tok = (int *)malloc((size_t)WHALE_TOK_INIT * sizeof(int));
        whale_inline_num = (double *)malloc((size_t)WHALE_TOK_INIT * sizeof(double));
        if (!whale_inline_tok || !whale_inline_num)
            return -1;
        whale_inline_cap = WHALE_TOK_INIT;
    }
    whale_inline_len = 0;
    whale_out_tok = whale_inline_tok;
    whale_out_num = whale_inline_num;
    whale_out_len = &whale_inline_len;
    whale_out_cap = &whale_inline_cap;
    whale_out_owner = -1;           /* the inline buffer, not go_* or a loop */
    for (i = 0; i < 4; i++) {
        saved_argmap[i] = whale_inline_argmap[i];
        whale_inline_argmap[i] = (i < callee->arg_count) ? arg_base + i : -1;
    }
    for (i = 0; i < callee->arg_count && i < 4; i++) {
        int cslot = arg_base + i;

        whale_inline_argt[i] = cur[var_count + cslot];
        whale_inline_argexpr[i] = whale_vexpr[cslot];
        whale_inline_argmat[i] = whale_vmat[cslot];
        whale_inline_argname[i] = whale_vname[cslot];
    }

    for (pos = 0; pos < len; ) {
        int op = (int)pc[pos];

        if (op != OP_define_field) {
            whale_const_kind = WHALE_CONST_NONE;
            whale_const_slot = -1;
        }
        int sz = whale_op_size_of(op);
        int ta, tb, fm;

        if (sz <= 0 || pos + sz > len)
            goto done;
        switch (op) {
        case OP_get_arg0: case OP_get_arg1: case OP_get_arg2: case OP_get_arg3:
        case OP_get_arg:
            {
                int a = (op == OP_get_arg) ? (int)whale_get_u16(pc + pos + 1) : op - OP_get_arg0;
                int t;

                if (a < 0 || a >= callee->arg_count || whale_inline_argmap[a] < 0)
                    goto done;
                /* The argument carries the type it has at the call site - a
                   numeric stays a number, an object stays an object slot.
                   Hard-typing it WHALE_T_NUM (the old behaviour) refused every
                   callee whose parameter is an object: setField(o, v) died on
                   its first get_field.

                   The value comes from the snapshot too, not from the caller's
                   live fold state: the body evaluates into those very slots, so
                   a re-read would pick up whatever the body last pushed there. */
                t = whale_inline_argt[a];
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[vr-inline] get_arg a=%d map=%d t=%d\n",
                            a, whale_inline_argmap[a], t);
                fm = fold_mark();
                if (whale_inline_argmat[a])
                    wt_vname(whale_inline_argname[a]);
                else
                    fold_inline_expr(&whale_inline_argexpr[a]);
                /* The snapshot is a whole WhaleVExpr, inv included: a literal or
                   argument at the call site stays loop-invariant in the body. */
                fold_set(sp, fm, whale_inline_argexpr[a].inv);
                cur[var_count + sp] = (whale_ty_t)t;
                sp++;
            }
            break;

        case OP_object:
            {
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    goto done;
                os = whale_objs++;
                if (inline_cols) {
                    /* No allocation at all: the literal's fields become this
                       function's frame columns (L<n>), exactly as the main loop
                       builds a literal that does not escape. `var v = make(i)`
                       in a render loop then costs zero heap work, and the reads
                       below are plain variable loads. The columns are declared
                       by the caller's prologue because it has a field-access
                       site of its own (whale_inline_cols_ok). */
                    int k;

                    for (k = 0; k < whale_inline_str_n; k++) {
                        wt_arr("sp", k); wt('='); wt_int(0); wt(';');
                        wt_col(k); wt('='); wt_int(0); wt(';');
                    }
                    /* The layout must be published, not just its length: every
                       store and read arm below resolves its column through
                       whale_str_col(whale_str_atoms, whale_str_n, atom). Setting
                       only the count left the atom table empty, so the very next
                       define_field found no column and refused the whole body -
                       the call site then fell back to the heap-struct path, which
                       is why `var o = make(); o.f = x` still allocated. */
                    whale_str_n = whale_inline_str_n;
                    for (k = 0; k < whale_inline_str_n; k++) {
                        whale_str_atoms[k] = whale_inline_str_atoms[k];
                        whale_str_vslot[k] = -1;
                    }
                    /* The body's field accesses resolve through
                       whale_slot_col(os, atom), so its slot has to be registered
                       or every one of them answers -1 and the body refuses
                       itself. The body owns the pool from 0: inline_cols requires
                       the caller to have no layout of its own yet. */
                    whale_slot_register(os, 0, whale_inline_str_n,
                                        whale_inline_str_atoms);
                    cur[var_count + sp] = WHALE_STRUCT_T(os);
                    sp++;
                    break;
                }
                if (whale_inline_str_n > 0) {
                    /* The caller pre-scanned this callee's define_field names:
                       build a real struct whose columns travel with it, and
                       let the initialiser stores below go through the data
                       pointer - the same shape the main loop emits for a
                       factory body. Without this an inlined factory pays
                       ObjNew + one helper per field, which eats the entire
                       win from not crossing into the engine.

                       The caller's prologue has already been emitted, so if it
                       did not declare `_wsc.wa` this body cannot be built here.
                       Refuse it: the call site then falls back to the fast call,
                       which is correct and merely a little slower. Emitting
                       anyway made TinyCC reject the whole unit. */
                    int k, afm;
                    if (!whale_gen_has_wa) {
                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[vr-inline] refused: caller has no _wsc.wa\n");
                        goto done;
                    }
                    afm = fold_mark();

                    for (k = 0; k < whale_inline_str_n; k++) {
                        wt_arr("wa", k); wt('='); wt_int(whale_inline_str_atoms[k]); wt(';');
                    }
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStructNew");
                    wt('('); wt_id("ctx"); wt(','); wt_id("_wsc"); wt('.');
                    wt_id("wa"); wt(',');
                    wt_int(whale_inline_str_n); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_id("_sdp"); wt('='); wt_id("JS_WhaleStructDataPtr");
                    wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(0); wt(')'); wt(';');
                    fold_commit(afm);
                    whale_str_fresh = os;
                    whale_str_fresh_n = whale_inline_str_n;
                    for (k = 0; k < whale_inline_str_n; k++)
                        whale_str_fresh_atoms[k] = whale_inline_str_atoms[k];
                } else {
                    fm = fold_mark();
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_OBJ_T(os);
                sp++;
            }
            break;

        case OP_define_field:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);

                if (sp < 2)
                    goto done;
                ta = cur[var_count + sp - 2];
                tb = cur[var_count + sp - 1];
                /* Frame-column literal (an inlined factory in a caller that has
                   no layout of its own): the field is a column variable, so the
                   store is `L<col> = <value>; sp[col] = 1;` - no heap object, no
                   helper call. A non-numeric value cannot live in a double
                   column, so it refuses the body (the call site then falls back
                   to the fast call, which builds a real struct). */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_str_col(whale_str_atoms, whale_str_n, atom);

                    if (col < 0)
                        goto done;
                    if (whale_type_is_num(tb)) {
                        fm = fold_mark();
                        whale_col_bool[col] = (tb == WHALE_T_BOOL);
                        wt_col(col); wt('='); fold_inline(sp - 1); wt(';');
                        wt_arr("sp", col); wt('='); wt_int(1); wt(';');
                        fold_commit(fm);
                        sp--;
                        break;
                    }
                    /* A field the double domain cannot hold - `props` carrying a
                       child vnode, `key` carrying null. It lives in an object
                       slot (the only place the collector can see it) and the
                       column's presence flag records mode 2, meaning "set, value
                       in obj slot sl[col]". Without this one non-numeric field
                       refused the whole frame-column path, so a vnode factory
                       allocated a heap object per node: measured 3ms (all
                       numeric) vs 40ms (one `key: null`) for the same loop. */
                    {
                        int vs;

                        if (!WHALE_IS_SLOT(tb))
                            goto done;
                        if (whale_str_vslot[col] < 0) {
                            if (whale_objs >= WHALE_CALL_BASE)
                                goto done;
                            whale_str_vslot[col] = whale_objs++;
                        }
                        vs = whale_str_vslot[col];
                        fm = fold_mark();
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(tb)); wt(',');
                        wt_int(vs); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        wt_arr("sp", col); wt('='); wt_int(2); wt(';');
                        fold_commit(fm);
                    }
                    sp--;
                    break;
                }
                if (!WHALE_IS_OBJ(ta))
                    goto done;
                /* An object value (a nested props object, a string key): hand
                   it to the engine like the main loop's ObjDefineValue arm
                   does. Only parked values travel - anything else refuses. */
                if (!whale_type_is_num(tb)) {
                    if (!WHALE_IS_VAL(tb) && !WHALE_IS_OBJ(tb))
                        goto done;
                    fm = fold_mark();
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineValue"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(','); wt_int(atom);
                    wt(','); wt_int(WHALE_IS_VAL(tb) ? WHALE_VAL_SLOT(tb) : WHALE_OBJ_SLOT(tb));
                    wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    sp--;
                    break;
                }
                /* The fresh window covers the inlined initialiser too. */
                if (whale_str_fresh == WHALE_OBJ_SLOT(ta)) {
                    int col = whale_str_col(whale_str_fresh_atoms, whale_str_fresh_n, atom);

                    if (col >= 0) {
                        fm = fold_mark();
                        wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                        wt_op(JS_OP_DOT); wt_id("tag"); wt('='); wt_int(8); wt(';');
                        wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                        wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt('=');
                        fold_inline(sp - 1); wt(';');
                        fold_commit(fm);
                        sp--;
                        break;
                    }
                }
                fm = fold_mark();
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineNum"); wt('(');
                wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(','); wt_int(atom); wt(',');
                fold_inline(sp - 1); wt(')'); wt(')');
                wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                fold_commit(fm);
                sp--;
            }
            break;

        case OP_get_field:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int fc, nm;

                if (sp < 1)
                    goto done;
                ta = cur[var_count + sp - 1];
                /* Frame-column literal: the read is the column variable itself. */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_str_col(whale_str_atoms, whale_str_n, atom);

                    if (col < 0)
                        goto done;
                    fm = fold_mark();
                    wt_col(col);
                    fold_set(sp - 1, fm, 0);   /* a memory read: never invariant */
                    cur[var_count + sp - 1] = WHALE_T_NUM;
                    break;
                }
                if (!WHALE_IS_SLOT(ta) || whale_fields >= WHALE_FIELD_CACHE ||
                    !whale_gen_has_field) {
                    if (whale_dbg_env("WHALE_JIT_DUMP"))
                        fprintf(stderr, "[vr-inline] get_field: ta=%d fields=%d\n", ta, whale_fields);
                    goto done;
                }
                fc = whale_fields++;
                nm = whale_vserial++;
                /* not a literal we can prove stable: keep the shape check */
                fold_obj_field_load(WHALE_SLOT(ta), atom, fc, -1, nm, 0);
                whale_vname[sp - 1] = nm;
                whale_vmat[sp - 1] = 1;
                whale_vexpr[sp - 1].inv = 0;   /* a memory read */
                cur[var_count + sp - 1] = WHALE_T_NUM;
            }
            break;

        case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
            {
                fm = fold_mark();
                wt_int(op - OP_push_0);
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
            }
            break;

        /* `i % 3` - the right operand of a class name. Same lowering as the main
           loop's OP_mod (fold_mod), which already carries the int fast path and
           the fmod fallback for the non-integral cases. */
        case OP_mod:
            {
                if (sp < 2)
                    goto done;
                ta = cur[var_count + sp - 2];
                tb = cur[var_count + sp - 1];
                if (!whale_type_is_num(ta) || !whale_type_is_num(tb))
                    goto done;
                fm = fold_mark();
                {
                    int inva = whale_vexpr[sp - 2].inv;
                    int invb = whale_vexpr[sp - 1].inv;

                    fold_mod(sp - 2, sp - 1);
                    fold_set(sp - 2, fm, inva && invb);
                }
                cur[var_count + sp - 2] = WHALE_T_NUM;
                sp--;
            }
            break;

        /* A literal string - the class name in `"c" + (i % 3)`. Parked as an
           opaque value, exactly as the main loop does, and remembered so a
           following add can key the concatenation cache on its atom. */
        case OP_push_atom_value:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    goto done;
                os = whale_objs++;
                fm = fold_mark();
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotAtom");
                wt('('); wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt_int(os);
                wt(')'); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('=');
                wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                fold_commit(fm);
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
                whale_last_atom_slot = os;
                whale_last_atom = atom;
                whale_const_kind = WHALE_CONST_ATOM;
                whale_const_atom = atom;
                whale_const_slot = os;
            }
            break;

        /* null / "" as a field value (vnode records hold both): park it like
           the main loop does, so the following define_field sees a VAL. */
        case OP_null: case OP_push_empty_string:
            {
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    goto done;
                os = whale_objs++;
                fm = fold_mark();
                wt_id(op == OP_null ? "JS_WhaleObjSlotNull"
                                    : "JS_WhaleObjSlotEmptyString");
                wt('('); wt_id("ctx"); wt(',');
                wt_int(os); wt(')'); wt(';');
                fold_commit(fm);
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
            }
            break;

/* Hand a binary operation to the engine when one operand is opaque.

   The generator refuses an operator as soon as a side is not a number, and that one
   refusal used to cost the whole function - a vnode record keeps a string key, so it
   never compiled at all. The engine has the real semantics in its js_*_slow
   functions; the values are already parked in slots, so all that is missing is the
   call. Numeric sides are materialised into a slot first, then the operation runs and
   the result is parked, keeping the value opaque (WHALE_T_VAL) as it should be.

   A macro rather than a function because whale_objs, cur and var_count are locals of
   whale_jit_gen. `ok` is set to 0 when there is no room to park the values, and the
   caller then falls back to giving up. */
/* Box operand slot k into object slot `slot`, as an expression (no trailing
   `;`): the call-argument sites need it inside `if (!(...))`. A boolean lives
   in the generator's double domain as 0/1, and boxing it with
   JS_WhaleObjSlotNum is visible to JS: `'eq=' + (a === b)` answered `eq=0`. */
#define WHALE_BOX_OPERAND(slot, type, k)                                  \
    do {                                                                  \
        if ((type) == WHALE_T_BOOL) {                                     \
            wt_id("JS_WhaleObjSlotBool"); wt('('); wt_id("ctx"); wt(','); \
            wt_int(slot); wt(','); wt('('); wk(JS_WK_INT); wt(')');       \
            wt('('); fold_inline(k); wt(')'); wt(')');                    \
        } else {                                                          \
            wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');  \
            wt_int(slot); wt(','); fold_inline(k); wt(')');               \
        }                                                                 \
    } while (0)

#define WHALE_EMIT_BINOP_VAL(op, ta, tb, ia, ib, ok)                      \
    do {                                                                  \
        int _sa, _sb, _os, _fm;                                           \
        /* A parked operand already owns a slot. WHALE_IS_SLOT covers OBJ and
           ARR as well as VAL: all three encode the slot the same way, and a
           slot that holds an object is exactly what the engine's slow path
           wants. Taking OBJ/ARR here is what stops the box path from being
           handed one - fold_inline() has no expression for a slot that
           carries a value, so it emitted `()` and the unit failed to parse. */ \
        int _va = WHALE_IS_SLOT(ta), _vb = WHALE_IS_SLOT(tb);              \
        /* A boolean is not a double to JS: `'eq=' + (a === b)` answered
           `eq=0` as soon as the compare was boxed through the numeric path.
           Treat one as a value so it takes the slot route below. */          \
        int _ba = (ta) == WHALE_T_BOOL, _bb = (tb) == WHALE_T_BOOL;       \
        /* Both operands have to be a double or a parked value, and a double
           has to have an expression to box: UNKNOWN has none (and no runtime
           representation the slow path could read), a STRUCT slot holds a C
           struct rather than a JSValue. Refusing here lets the caller hand
           the single instruction to the step path instead of emitting a call
           with an empty argument. */                              \
        int _okt = (whale_type_is_num(ta) || _va) &&                      \
                   (whale_type_is_num(tb) || _vb) &&                      \
                   (_va || whale_vmat[ia] || whale_vexpr[ia].len > 0) &&  \
                   (_vb || whale_vmat[ib] || whale_vexpr[ib].len > 0);    \
        /* How many fresh object slots the arm below will take: one per operand
           that is not parked, plus the result when the left side was not
           parked. The result always gets a slot of its own: reusing the parked
           operand's slot overwrote it, and a parked parameter is read more than
           once - `fib(n-1)+fib(n-2)` computed `(n-1)-2` because the first
           subtraction wrote its result into the argument's own slot. */      \
        int _need = (_va && _vb) ? 1                                          \
                  : ((_va != _vb && !_ba && !_bb) ? 1                         \
                     : (2 * (!_va) + (!_vb) + 1));                            \
        ok = 0;                                                           \
        if (_okt && whale_objs + _need <= WHALE_CALL_BASE) {              \
            _fm = fold_mark();                                            \
            if (_va != _vb && !_ba && !_bb) {                             \
                /* one parked, one double */                              \
                _sa = _va ? WHALE_VAL_SLOT(ta) : WHALE_VAL_SLOT(tb);      \
                _os = whale_objs++;                                       \
                wk(JS_WK_IF); wt('('); wt('!');                           \
                wt_id("JS_WhaleBinopValNum"); wt('('); wt_id("ctx");      \
                wt(','); wt_int(op); wt(','); wt_int(_sa); wt(',');       \
                fold_inline(_va ? ib : ia); wt(',');                      \
                wt_int(_va ? 0 : 1); wt(','); wt_int(_os);                \
                wt(')'); wt(')'); wt('{');                                \
                wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');     \
                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');            \
            } else {                                                      \
                _sa = _va ? WHALE_VAL_SLOT(ta) : whale_objs++;            \
                _sb = _vb ? WHALE_VAL_SLOT(tb) : whale_objs++;            \
                _os = whale_objs++;                                       \
                if (!_va) {                                               \
                    WHALE_BOX_OPERAND(_sa, ta, ia); wt(';');              \
                }                                                         \
                if (!_vb) {                                               \
                    WHALE_BOX_OPERAND(_sb, tb, ib); wt(';');              \
                }                                                         \
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleBinopVal");\
                wt('('); wt_id("ctx"); wt(','); wt_int(op); wt(',');      \
                wt_int(_sa); wt(','); wt_int(_sb); wt(','); wt_int(_os);  \
                wt(')'); wt(')'); wt('{');                                \
                whale_emit_pending_exception(handler); wt('}');           \
            }                                                             \
            fold_commit(_fm);                                             \
            cur[var_count + ia] = WHALE_VAL_T(_os);                       \
            ok = 1;                                                       \
        }                                                                 \
    } while (0)

/* `"prefix" + <small int>`, the shape a render loop's class name has. The
   general path above calls into js_add_slow on every trip; this one has a tiny
   result cache keyed by (left atom, right int), so a repeated `"c" + (i % 3)`
   is two compares and a dup. Emitted only for OP_add where the left operand is a
   literal atom this compilation emitted (push_atom_value): then the atom is a
   compile-time constant, which is what makes the key cheap. */
#define WHALE_EMIT_CONCAT_ATOM_INT(atom, tb, ia, ib, ok)                  \
    do {                                                                  \
        int _sb, _os, _fm;                                                \
        ok = 0;                                                           \
        if (whale_type_is_num(tb) && whale_objs + 2 <= WHALE_CALL_BASE) { \
            _sb = whale_objs++;                                           \
            _os = whale_objs++;                                           \
            _fm = fold_mark();                                            \
            WHALE_BOX_OPERAND(_sb, tb, ib); wt(';');                      \
            wk(JS_WK_IF); wt('('); wt('!');                               \
            wt_id("JS_WhaleConcatAtomInt"); wt('('); wt_id("ctx");        \
            wt(','); wt_int(atom); wt(','); wt_int(_sb); wt(',');         \
            wt_int(_os); wt(')'); wt(')'); wt('{');                       \
            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleBinopVal");    \
            wt('('); wt_id("ctx"); wt(','); wt_int(OP_add); wt(',');      \
            /* `ia` is the stack index the value sits at, not its object     \
               slot: the left operand is the parked atom, so the fallback    \
               has to name the slot the VAL type carries. Passing the stack  \
               index read whatever slot happened to share the number - slot  \
               0 is `this`, and `"i=" + this.i` answered                 \
               `[object Object]1` for every call that did not deopt. */      \
            wt_int(WHALE_VAL_SLOT(cur[var_count + ia])); wt(',');         \
            wt_int(_sb); wt(','); wt_int(_os);                            \
            wt(')'); wt(')'); wt('{');                                    \
            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');         \
            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');                \
            wt('}');                                                      \
            fold_commit(_fm);                                             \
            cur[var_count + ia] = WHALE_VAL_T(_os);                       \
            ok = 1;                                                       \
        }                                                                 \
    } while (0)

        case OP_add: case OP_sub: case OP_mul: case OP_div:
            {
                int opid = (op == OP_add) ? JS_OP_ADD : (op == OP_sub) ? JS_OP_SUB :
                           (op == OP_mul) ? JS_OP_MUL : JS_OP_DIV;

                if (sp < 2)
                    goto done;
                ta = cur[var_count + sp - 2];
                tb = cur[var_count + sp - 1];
                if (!whale_type_is_num(ta) || !whale_type_is_num(tb)) {
                    /* `"c" + (i % 3)` inside an inlined factory: the left side
                       is the literal atom this body just pushed, so the cached
                       concatenation applies here too. */
                    int okv = 0;

                    if (op == OP_add && WHALE_IS_VAL(ta) && whale_last_atom >= 0 &&
                        WHALE_VAL_SLOT(ta) == whale_last_atom_slot)
                        WHALE_EMIT_CONCAT_ATOM_INT(whale_last_atom, tb, sp - 2,
                                                   sp - 1, okv);
                    if (!okv)
                        goto done;
                    sp--;
                    break;
                }
                fm = fold_mark();
                {
                    /* Both operands' invariance, not just the last one inlined:
                       the result is invariant only if both sides are. */
                    int inva = whale_vexpr[sp - 2].inv;
                    int invb = whale_vexpr[sp - 1].inv;

                    fold_inline(sp - 2); wt_op(opid); fold_inline(sp - 1);
                    fold_set(sp - 2, fm, inva && invb);
                }
                cur[var_count + sp - 2] = WHALE_T_NUM;
                sp--;
            }
            break;

        case OP_return:
            {
                if (sp < 1)
                    goto done;
                ta = cur[var_count + sp - 1];
                fm = fold_mark();
                if (WHALE_IS_STRUCT(ta)) {
                    /* The layout lives in this compilation's frame columns, and the
                       caller is in the same compilation - so the result travels as
                       the type itself. No copy into an object slot and no round trip
                       through the heap: an inlined `make()` hands its object to the
                       caller as the columns it was already written to.

                       This is what lets an object that "came from another function"
                       be laid out: after inlining there is no other function, and
                       nothing in between can change a property table. */
                    ret = ta;
                } else if (WHALE_IS_OBJ(ta) &&
                           whale_str_fresh == WHALE_OBJ_SLOT(ta)) {
                    /* The object this body just built is still the fresh struct
                       window: its columns are live in _sdp, and the slot is in
                       the caller's frame. Hand the type back as it is. Copying
                       it into a second slot (what the arm below does) both cost
                       a dup and broke the window's identity, so the caller's
                       `v.type` could not take the column read - it fell back to
                       five JS_WhaleObjFieldNum calls and then deopted on the
                       `props` column, which is an object. */
                    ret = ta;
                } else if (WHALE_IS_SLOT(ta)) {
                    /* An object result cannot live in a double slot, so park it in
                       one of its own - the caller then sees a slot value, which is
                       what it would have seen from the compiled form. */
                    int os = whale_objs++;

                    if (os >= WHALE_CALL_BASE)
                        goto done;
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    ret = WHALE_VAL_T(os);
                } else if (whale_type_is_num(ta)) {
                    int nm = whale_vserial++;
                    int fm = 0;

                    wt_arr("v", nm); wt('='); fold_inline(sp - 1); wt(';');
                    whale_vname[sp - 1] = nm;
                    whale_vmat[sp - 1] = 1;
                    ret = WHALE_T_NUM;
                } else {
                    goto done;
                }
                fold_commit(fm);
                cur[var_count + sp - 1] = (whale_ty_t)ret;
                goto done;
            }

        default:
            goto done;
        }
        pos += sz;
    }

  done:
    if (whale_dbg_env("WHALE_JIT_DUMP") && ret < 0)
        fprintf(stderr, "[vr-inline] refused at pos=%d op=%d (%s) sp=%d\n",
                pos, pc[pos], whale_op_name((int)pc[pos]), sp);
    whale_inline_result = (ret >= 0) ? sp - 1 : -1;
    if (ret < 0) {
        /* A refused body leaves its mark on the caller's state: the slots it
           evaluated into, the object slot its OP_object may have taken, and a
           fresh struct window whose StructNew tokens the caller is about to
           truncate away. The call site falls back to the general call path,
           which reads all of these as they were at entry - so put them back. */
        for (i = 0; i < callee->arg_count && i < 4; i++) {
            int cslot = arg_base + i;

            cur[var_count + cslot] = whale_inline_argt[i];
            whale_vexpr[cslot] = whale_inline_argexpr[i];
            whale_vmat[cslot] = whale_inline_argmat[i];
            whale_vname[cslot] = whale_inline_argname[i];
        }
        whale_objs = saved_objs;
        whale_str_fresh = saved_fresh;
        whale_vserial = saved_vserial;
        whale_inline_len = 0;           /* a refused body's statements die here */
    }
    /* back to the enclosing output whatever happened: on success the buffer
       stays filled and the call site appends it - after any guard it still has
       to emit, which is why the append is not done here. The call site's
       truncate of the workspace then drops nothing but stray argument tokens. */
    whale_out_tok = saved_out_tok;
    whale_out_num = saved_out_num;
    whale_out_len = saved_out_len;
    whale_out_cap = saved_out_cap;
    whale_out_owner = saved_out_owner;
    for (i = 0; i < 4; i++)
        whale_inline_argmap[i] = saved_argmap[i];
    return ret;
}
/* Append a successful body's buffered statements to the enclosing output. The
   call site calls this after emitting whatever must precede the body in program
   order - the VRFN guard, whose emission had to wait until the body was known
   to inline, because a committed statement cannot be taken back on refusal. */
static void whale_inline_out_append(void)
{
    int i;

    if (whale_inline_len > 0 && !whale_out_reserve(whale_inline_len))
        return;
    for (i = 0; i < whale_inline_len && *whale_out_len < *whale_out_cap; i++) {
        whale_out_num[*whale_out_len] = whale_inline_num[i];
        whale_out_tok[(*whale_out_len)++] = whale_inline_tok[i];
    }
}
/* The observations for the function being generated: the generator compiles one
   function at a time, so this does not need to travel through every call. */
static const void *whale_prof_now;
/* Generic (unspecialized) compile mode: 1 forces every speculation summary
   down (shape_stable, prof-mono, int-region) so the function compiles to the
   fallback shape instead of bailing. Set per compilation at gen entry. */
static int whale_generic_mode;

/* Did this site hold exactly one shape the whole way through the warm-up?

   That is the evidence the static analysis cannot produce. `whale_shape_stable`
   requires the function to make no calls at all, so a record built by a call -
   `var o = make()` - fails it even when the shape never moves. And a failing site is
   not merely a missed optimisation: the generated condition is
   `fv[fc] != fver || fs[fc] != JS_WhaleObjShape(...)`, and _ws.fver is a global
   version bumped by ANY shape change, so a function that creates an object per
   iteration re-resolves on nearly every access.

   One observed shape says the site behaved as a constant for a hundred calls. It is
   an observation, not a proof - a shape could still change later - but the general
   form is what handles that, and it is what runs when this returns false. */
/* The union of the field atoms seen across this site's observed shapes, in a stable
   order, or 0 when there is nothing to lay out.

   The union rather than a single shape, because reserving a slot is cheap and missing
   one is not: a field that only some of the observed shapes carry still gets its own
   double and a presence flag, which costs eight bytes and keeps the access native
   instead of dropping to a shape check plus a heap chase. That also covers the case
   where the same variable is assigned quite different objects down different
   branches - the layout simply covers both.

   Fields are matched by atom, so the same property reached through two shapes is one
   slot. `atoms` is filled in first-seen order, which is stable for a given
   observation and therefore gives a fixed layout. */
static int whale_struct_fields(unsigned off, int *atoms, int max)
{
    const void *shapes[8];
    int n, i, j, k = 0;

    if (off == 0 || whale_prof_now == NULL || max <= 0)
        return 0;
    n = JS_WhaleProfShapes(whale_prof_now, off, shapes, 8);
    for (i = 0; i < n; i++) {
        int fa[WHALE_ATOM_MAX];
        int fn = JS_WhaleShapeFields(shapes[i], fa, WHALE_ATOM_MAX);

        for (j = 0; j < fn; j++) {
            int seen = 0, m;

            for (m = 0; m < k; m++)
                if (atoms[m] == fa[j]) { seen = 1; break; }
            if (!seen && k < max)
                atoms[k++] = fa[j];
        }
    }
    return k;
}

/* The column a field atom occupies in a layout, or -1 when it is not in it.
   Takes the layout explicitly because the layout itself lives in whale_jit_gen's
   frame (whale_str_atoms / whale_str_n). */
/* Emit the variable name for column pool index `k`.

   The columns are the storage of every laid-out object in the function, so their
   count is per-OBJECT-SLOT x per-field, not per-function. One prefix runs out: the
   L names are `L<var_count + i>` with i < WHALE_ATOM_MAX, i.e. 32 columns, and two
   objects with a handful of fields each already compete for them.

   A second prefix costs nothing - the variables are plain doubles declared in the
   prologue either way - and TCC indexes a fixed base by a literal exactly the same.
   So pool index k is `L<k>` for k < 32 and `M<k - 32>` above that. */
/* Emit the variable name for column pool index `k`.

   `C`/`D`, not `L`/`M`: `L<number>` are the jump LABELS this generator emits
   (`L<pos>:`), and a column landing on the same number produced
   `double L4 = 0;` beside `L4:` - TinyCC rejected the unit and the function
   silently stayed interpreted. The old numbering avoided the clash only by
   accident: the pool started at `var_count`, the labels use bytecode offsets,
   and both happened to stay small.

   Two prefixes because a variable name carries one prefix and the pool has to
   hold every laid-out object's columns.

   A pool index past what the prologue declared is a generator bug, not a runtime
   condition: it would name an undeclared variable and the whole unit would fail
   to compile. It is recorded so the caller can bail loudly instead of shipping a
   unit that silently falls back to the interpreter. */
static int whale_col_declared;
static int whale_col_overflow;

static void wt_col(int k)
{
    if (k >= whale_col_declared)
        whale_col_overflow = 1;
    if (k < WHALE_ATOM_MAX)
        wt_slot("C", k);
    else
        wt_slot("D", k - WHALE_ATOM_MAX);
}

/* The generator's double domain carries a boolean as 0/1, so every helper that
   hands a value to the engine has to know whether it is boxing a number or a
   boolean - through the numeric helper a comparison result becomes the number
   1 and `typeof` says 'number'.

   These two emit the choice instead of each store site spelling it out. The
   per-site `if (type == WHALE_T_BOOL)` patches this replaced kept missing arms
   (the plain define_field path, put_var_ref, ...): a boolean is a *number* to
   whale_type_is_num, so any site that tests only that accepts it and then
   boxes it as one. Naming the helper through wt_num_helper makes the choice
   part of every numeric store by construction. */
static void wt_num_helper(int type, const char *num, const char *boolsym)
{
    wt_id(type == WHALE_T_BOOL ? boolsym : num);
}

/* The value argument of such a helper: a boolean needs the int cast, a double
   is passed as it stands. */
static void wt_num_val(int type, int k)
{
    if (type == WHALE_T_BOOL) {
        wt('('); wk(JS_WK_INT); wt(')'); wt('(');
        fold_inline(k); wt(')');
    } else {
        fold_inline(k);
    }
}

static int whale_str_col(const int *atoms, int n, int atom)
{
    int i;

    for (i = 0; i < n; i++)
        if (atoms[i] == atom)
            return i;
    return -1;
}

/* The pool index holding field `atom` of the object in slot `os`, or -1 when that
   object has no layout or no such column. Every field store and read on an
   unboxed object resolves through this; the slot's base is what keeps two
   objects' fields apart. */
static int whale_slot_col(int os, int atom)
{
    int c;

    if (os < 0 || os >= WHALE_LAYOUT_SLOTS || whale_slot_base[os] < 0)
        return -1;
    /* The object's own atom list, not the function-wide union: a literal that
       never assigns `q` must not reserve a column for it. */
    c = whale_str_col(whale_slot_atoms[os], whale_slot_n[os], atom);
    if (c < 0)
        return -1;
    return whale_slot_base[os] + c;
}

/* Register a laid-out object: its columns start at `base`, number `n`, and hold
   `atoms[0..n)` in that order. */
static void whale_slot_register(int os, int base, int n, const int *atoms)
{
    int k;

    if (os < 0 || os >= WHALE_LAYOUT_SLOTS)
        return;
    whale_slot_base[os] = base;
    whale_slot_n[os] = n;
    for (k = 0; k < n && k < WHALE_ATOM_MAX; k++)
        whale_slot_atoms[os][k] = atoms[k];
    if (base + n > whale_pool_next)
        whale_pool_next = base + n;
}


/* Same-shape factory probe for in-place update at the vr-inline call site.
   Answers whether the callee `return { a: o.a, ... }` copies every field from
   one object argument (the source) except one column that takes a numeric
   argument (the update) - the setField shape. Simulates the body's stack with
   types only (no emission): get_arg takes the caller's slot type, get_field
   requires the source slot, define_field on the fresh literal records which
   argument fed each column. On success fills whale_fuse_* (vidx/argc/src
   slot/src arg/literal columns/changed-column index) and returns 1; the
   emitter then expands the call into one field-cache store on the source
   slot, with no call and no allocation. Anything else returns 0 for the
   normal vr-inline / fast-call path. */
static int whale_fuse_probe(const JSWhaleFuncInfo *callee, const uint8_t *cpc,
                            int clen, whale_ty_t *cur, int var_count, int sp,
                            int argc, int vidx)
{
    int cpos, csz, ndef = 0;
    int atoms[WHALE_ATOM_MAX];
    int fed[WHALE_ATOM_MAX];
    int k, csp = 0;
    whale_ty_t ctyp[WHALE_JIT_MAX_SLOTS];
    int8_t csrc[WHALE_JIT_MAX_SLOTS];
    int srcarg = -1, numarg = -1;

    for (k = 0; k < WHALE_JIT_MAX_SLOTS; k++)
        csrc[k] = -1;

    if (argc != callee->arg_count || argc <= 0 || argc > 4)
        return 0;   /* positional mapping below assumes an exact match */
    for (k = 0; k < WHALE_ATOM_MAX; k++)
        fed[k] = -2;
    /* pass 1: the literal columns, in definition order */
    for (cpos = 0; cpos < clen; ) {
        int cop = cpc[cpos];

        csz = whale_op_size_of(cop);
        if (csz <= 0 || cpos + csz > clen)
            return 0;
        if (cop == OP_define_field) {
            if (ndef >= WHALE_ATOM_MAX)
                return 0;
            atoms[ndef++] = (int)whale_get_u32(cpc + cpos + 1);
        } else if (cop != OP_object && cop != OP_get_arg &&
                   cop != OP_get_arg0 && cop != OP_get_arg1 &&
                   cop != OP_get_arg2 && cop != OP_get_arg3 &&
                   cop != OP_get_field && cop != OP_return) {
            return 0;   /* not a pure factory body */
        }
        cpos += csz;
    }
    if (ndef <= 0 || ndef > WHALE_ATOM_MAX)
        return 0;
    /* pass 2: simulate types. Exactly one object argument may feed fields. */
    for (cpos = 0; cpos < clen; ) {
        int cop = cpc[cpos];

        csz = whale_op_size_of(cop);
        if (csz <= 0 || cpos + csz > clen)
            return 0;
        if (cop == OP_object) {
            if (csp >= WHALE_JIT_MAX_SLOTS)
                return 0;
            ctyp[csp++] = WHALE_T_UNKNOWN + 1;  /* fresh literal marker */
        } else if (cop == OP_get_arg || (cop >= OP_get_arg0 &&
                   cop < OP_get_arg0 + 4)) {
            int a = (cop == OP_get_arg) ? (int)whale_get_u16(cpc + cpos + 1)
                                        : cop - OP_get_arg0;
            int t;

            if (a < 0 || a >= callee->arg_count || a >= 4)
                return 0;
            t = cur[var_count + sp - argc + a];
            if (csp >= WHALE_JIT_MAX_SLOTS)
                return 0;
            /* record the argument INDEX on a side stack: the type alone
               cannot tell two object arguments apart. csrc mirrors ctyp. */
            ctyp[csp] = (whale_ty_t)t;
            csrc[csp] = a;
            csp++;
        } else if (cop == OP_get_field) {
            int at = (int)whale_get_u32(cpc + cpos + 1);
            int di = -1, q;

            if (csp < 1)
                return 0;
            if (!WHALE_IS_SLOT(ctyp[csp - 1]))
                return 0;
            if (srcarg >= 0 && csrc[csp - 1] != srcarg)
                return 0;   /* two object arguments feed fields: not our shape */
            srcarg = csrc[csp - 1];
            for (q = 0; q < ndef; q++)
                if (atoms[q] == at) { di = q; break; }
            if (di < 0)
                return 0;
            if (fed[di] != -2)
                return 0;   /* same column defined twice */
            fed[di] = csrc[csp - 1];
            ctyp[csp - 1] = WHALE_T_NUM;
        } else if (cop == OP_define_field) {
            int at = (int)whale_get_u32(cpc + cpos + 1);
            int di = -1, q;

            if (csp < 2)
                return 0;
            for (q = 0; q < ndef; q++)
                if (atoms[q] == at) { di = q; break; }
            if (di < 0)
                return 0;
            /* the value side decides: a source-fed number means "copied
               from the source" (its get_field already recorded the column),
               the OTHER argument fed as a number means the update. An
               ICONST/small-int temporary or any other feeder is neither:
               not our shape. */
            if (ctyp[csp - 1] == WHALE_T_NUM && csrc[csp - 1] == srcarg &&
                fed[di] == srcarg) {
                /* copy column already recorded by its get_field: nothing
                   to do, the value below IS the source's column */
            } else if (whale_type_is_num(ctyp[csp - 1]) &&
                       csrc[csp - 1] >= 0 && csrc[csp - 1] != srcarg &&
                       (numarg < 0 || csrc[csp - 1] == numarg) &&
                       fed[di] == -2) {
                fed[di] = -3;   /* the one updated column */
                numarg = csrc[csp - 1];
            } else {
                return 0;
            }
            csp--;  /* object stays */
        } else if (cop == OP_return) {
            break;
        }
        cpos += csz;
    }
    /* every literal column defined exactly once; all but one copy the single
       source argument; the remaining one takes a numeric argument. */
    {
        int ncopy = 0, nupd = 0, j;

        if (srcarg < 0)
            return 0;
        /* in-place means shared storage: the arguments must be caller-owned.
           A slot the callee's own evaluation produced (an un-parked fresh
           literal, a folded temporary) would be clobbered or aliased by the
           store that follows. Only the patterns the loop actually feeds are
           accepted: the source is a parked object (a local, or a value the
           loop carried), the update is a plain number. */
        if (!WHALE_IS_SLOT(cur[var_count + sp - argc + srcarg]))
            return 0;
        if (numarg < 0 || numarg == srcarg)
            return 0;
        if (!whale_type_is_num(cur[var_count + sp - argc + numarg]))
            return 0;
        for (j = 0; j < ndef; j++) {
            if (fed[j] == srcarg)
                ncopy++;
            else if (fed[j] == -3)
                nupd++;
            else
                return 0;
        }
        if (ncopy != ndef - 1 || nupd != 1)
            return 0;
    }
    whale_fuse_vidx = vidx;
    whale_fuse_argc = argc;
    whale_fuse_srcslot = WHALE_SLOT(cur[var_count + sp - argc + srcarg]);
    whale_fuse_srcarg = srcarg;
    whale_fuse_n = ndef;
    for (k = 0; k < ndef; k++)
        whale_fuse_atoms[k] = atoms[k];
    whale_fuse_numk = numarg;
    /* the one literal column the numeric argument fed */
    for (k = 0; k < ndef; k++)
        if (fed[k] == -3) { whale_fuse_upd = k; break; }
    return 1;
}

/* In-place emitter for a probed same-shape factory call: `st = setField(st, v)`
   becomes one field-cache store of column `whale_fuse_upd` into the SOURCE
   slot, behind the same VRFN identity guard the normal vr-inline path emits.
   No StructNew, no call, no copy stores: columns the factory copied already
   hold the source's values, so rewriting them is pure waste - and worse, it
   would dirty the columns the loop's later reads resolve through the same
   field cache. The result slot IS the source slot: the fused call returns the
   object it was given, mutated, which is exactly what the interpreter's fresh
   object contains column-for-column.

   Proxy/setter detection is the resolve itself: find_own_property answers
   NULL for an accessor and ObjFieldPtr deopts, so a trigger runs only where
   the language says a store runs - on the source object, once.

   Emits the guard first (it must precede the store), then the resolve+store
   through one fresh cache pair, then fixes up the call-site stack: the stray
   argument tokens die at `fm`, the result is the source type, sp collapses
   to func_slot+1 - the same contract the vr-inline success path honours.
   `fields_p` is the generator's own cache counter (the file-scope
   whale_fields is shadowed inside whale_jit_gen, so the emitter cannot name
   it); `expect_slot` is the guard-table index for the same reason. */
static void whale_fuse_emit(int *sp, whale_ty_t *cur, int var_count,
                            int func_slot, int fm, int vidx, int expect_slot,
                            int *fields_p)
{
    int fc, srcslot = whale_fuse_srcslot;
    int updat = whale_fuse_atoms[whale_fuse_upd];
    int stk = *sp - whale_fuse_argc + whale_fuse_numk;
    int gfm;

    fc = (*fields_p)++;
    /* guard: the slot must still hold the probed function */
    gfm = fold_mark();
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefIsFn");
    wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
    wt_int(vidx); wt(','); wt_int(expect_slot); wt(')'); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    fold_commit(gfm);
    /* resolve next: it emits its own deopts (accessor, missing column,
       non-numeric old value), and a committed store cannot be taken back -
       so the guard ordering the vr-inline path relies on applies here too,
       resolve before store, both preceded by the guard. Note the resolve
       commits itself (fold_obj_field_resolve marks and commits internally),
       so no outer mark/commit here - wrapping one around it emitted the
       resolve twice per iteration. */
      fold_obj_field_resolve(srcslot, updat, fc, -1, 0);
    /* the update value must survive as a C variable: it is read inside the
       store statement, past the argument tokens' truncation point */
    fold_materialize(stk);
    {
        int sfm = fold_mark();

        wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
        wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt('=');
        fold_inline(stk); wt(';');
        fold_commit(sfm);
    }
    JS_WhaleTokSinkTruncate(fm); whale_comma_open = 0;
    cur[var_count + func_slot] = cur[var_count + *sp - whale_fuse_argc + whale_fuse_srcarg];
    *sp = func_slot + 1;
}

/* The layout a settled object has: the attributes its observed shapes carry
   often enough, most-covered first. Coverage is per distinct shape (the same
   shape seen at ten sites counts once - it is one layout, not ten votes), and
   the bar is 40% of shapes - lower than the old unanimous-mono rule, so a
   mildly polymorphic program still lays out instead of falling back to the map
   for everything. The gcc second compilation drops the bar to zero (every
   known attribute, memory permitting): its code is better enough to pay for
   wider structs.

   The shapes are the *access* sites' shapes, not a creation point - what was
   observed is what the fields are, so it does not matter which function
   created the object. That is what lets an object that arrives as a call's
   result be laid out like one built here. */
/* Can the literal at bytecode position `pos` be built with one
   JS_WhaleObjBuild call? Yes when pass 1 recorded its field set, the count fits
   the masks, and no jump lands inside the build - a fused literal allocates at
   its LAST field, so a branch into the middle would read an unallocated slot.
   `*expect` receives the field count, which is how the define_field arm knows it
   has seen the last field. */
static int whale_build_literal_ok(const int *counts, int ncounts,
                                  const int *positions, const int *ends,
                                  const uint8_t *targets, int len, int pos,
                                  int *expect)
{
    int i, p;

    if (ncounts <= 0 || !counts || !positions || !expect)
        return 0;
    for (i = 0; i < ncounts; i++) {
        if (positions[i] != pos)
            continue;
        if (counts[i] <= 0 || counts[i] > 32)
            return 0;
        if (targets && ends) {
            for (p = pos + 1; p < ends[i] && p <= len; p++)
                if (targets[p])
                    return 0;
        }
        *expect = counts[i];
        return 1;
    }
    return 0;
}

/* Emit the single fused build call for the pending literal. `n` fields, all
   doubles staged in _wb[0..n), atoms in _wsc.wa[0..n). `bool_mask` has bit k
   set for a field whose value is a comparison result: the double domain carries
   it as 0/1 and the helper has to box it as a JS boolean. */
static void whale_emit_build(int slot, int n, const int *atoms, unsigned bool_mask)
{
    int k, fm = fold_mark();

    for (k = 0; k < n; k++) {
        wt_arr("wa", k); wt('='); wt_int(atoms[k]); wt(';');
    }
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjBuild");
    wt('('); wt_id("ctx"); wt(','); wt_int(slot); wt(',');
    wt_id("_wsc"); wt('.'); wt_id("wa"); wt(','); wt_int(n); wt(',');
    wt_id("_wb"); wt(','); wt_int(0); wt(',');
    wt_int(n >= 32 ? -1 : (int)((1u << n) - 1u)); wt(','); wt_int(0); wt(',');
    wt_int((int)bool_mask);
    wt(')'); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    fold_commit(fm);
}

/* Build a numeric literal AND store it into an array element in one call:
   `a[i] = { x: <num>, ... }`. `idx_slot` is the `v<n>` temporary holding the
   index. */
static void whale_emit_build_store(int arr_slot, int obj_slot, int n,
                                   const int *atoms, int idx_slot, unsigned bool_mask)
{
    int k, fm = fold_mark();

    for (k = 0; k < n; k++) {
        wt_arr("wa", k); wt('='); wt_int(atoms[k]); wt(';');
    }
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjBuildStore");
    wt('('); wt_id("ctx"); wt(','); wt_int(arr_slot); wt(',');
    wt_arr("v", idx_slot); wt(','); wt_int(obj_slot); wt(',');
    wt_id("_wsc"); wt('.'); wt_id("wa"); wt(','); wt_int(n); wt(',');
    wt_id("_wb"); wt(','); wt_int(n >= 32 ? -1 : (int)((1u << n) - 1u)); wt(',');
    wt_int((int)bool_mask);
    wt(')'); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    fold_commit(fm);
}

/* Give up on the pending fused build without losing the fields already staged:
   allocate the object and define what has been collected so far. The caller
   then handles the current field on the ordinary path.

   This exists because the emit pass knows each field's real type while pass 1
   only knows the shape of the bytecode. `{ id: i, cls: "c" + i % 3 }` looks
   uniform to the scanner but its second value is a string, so the fusion cannot
   cover it - and refusing to fuse after the first field had already been staged
   left the object never allocated, which is what made vnode_build's render loop
   write into a stale slot. */
static void whale_abort_build(int slot, int n, const int *atoms, unsigned bool_mask)
{
    int k, fm;

    if (n <= 0) {
        fm = fold_mark();
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
        wt_id("ctx"); wt(','); wt_int(slot); wt(')'); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        fold_commit(fm);
        return;
    }
    fm = fold_mark();
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
    wt_id("ctx"); wt(','); wt_int(slot); wt(')'); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    for (k = 0; k < n; k++) {
        int isb = (bool_mask >> k) & 1u;

        wk(JS_WK_IF); wt('('); wt('!');
        wt_id(isb ? "JS_WhaleObjDefineBool" : "JS_WhaleObjDefineNum");
        wt('('); wt_id("ctx"); wt(','); wt_int(slot); wt(',');
        wt_int(atoms[k]); wt(',');
        if (isb) {
            wt('('); wk(JS_WK_INT); wt(')'); wt('(');
            wt_id("_wb"); wt('['); wt_int(k); wt(']'); wt(')');
        } else {
            wt_id("_wb"); wt('['); wt_int(k); wt(']');
        }
        wt(')'); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    }
    fold_commit(fm);
}

static int whale_layout_from_sites(const int *sites, int nsites, int *atoms, int max,
                                     int pct)
{
    const void *shapes[WHALE_ATOM_MAX];
    int nshapes = 0, s, i;
    int cand[WHALE_ATOM_MAX], cnt[WHALE_ATOM_MAX], n = 0;

    /* pct <= 0 means every known attribute (the gcc second compilation). */
    for (s = 0; s < nsites; s++) {
        const void *one[8];
        int on, k;

        if (sites[s] == 0 || whale_prof_now == NULL)
            continue;
        on = JS_WhaleProfShapes(whale_prof_now, (unsigned)sites[s], one, 8);
        for (k = 0; k < on && nshapes < WHALE_ATOM_MAX; k++) {
            int m, seen = 0;

            for (m = 0; m < nshapes; m++)
                if (shapes[m] == one[k]) { seen = 1; break; }
            if (!seen)
                shapes[nshapes++] = one[k];
        }
    }
    for (s = 0; s < nshapes; s++) {
        int fa[WHALE_ATOM_MAX];
        int fn = JS_WhaleShapeFields(shapes[s], fa, WHALE_ATOM_MAX);
        int q;

        for (q = 0; q < fn && n < WHALE_ATOM_MAX; q++) {
            int m, seen = 0;

            for (m = 0; m < n; m++)
                if (cand[m] == fa[q]) { seen = 1; break; }
            if (seen)
                continue;
            {
                int c = 0, t;

                for (t = 0; t < nshapes; t++) {
                    int fb[WHALE_ATOM_MAX];
                    int fm = JS_WhaleShapeFields(shapes[t], fb,
                                                 WHALE_ATOM_MAX);
                    int u;

                    for (u = 0; u < fm; u++)
                        if (fb[u] == fa[q]) { c++; break; }
                }
                if (pct > 0 && nshapes > 0 && c * 100 < pct * nshapes)
                    continue;
            }
            cand[n] = fa[q];
            cnt[n] = 0;
            {
                int t;

                for (t = 0; t < nshapes; t++) {
                    int fb[WHALE_ATOM_MAX];
                    int fm = JS_WhaleShapeFields(shapes[t], fb,
                                                 WHALE_ATOM_MAX);
                    int u;

                    for (u = 0; u < fm; u++)
                        if (fb[u] == fa[q]) { cnt[n]++; break; }
                }
            }
            n++;
        }
    }
    /* most-covered first; truncation then keeps the hottest columns */
    for (i = 0; i < n; i++) {
        int j, bj = i;

        for (j = i + 1; j < n; j++)
            if (cnt[j] > cnt[bj])
                bj = j;
        if (bj != i) {
            int t = cand[i]; cand[i] = cand[bj]; cand[bj] = t;
            t = cnt[i]; cnt[i] = cnt[bj]; cnt[bj] = t;
        }
    }
    {
        int k = n < max ? n : max;

        for (i = 0; i < k; i++)
            atoms[i] = cand[i];
        return k;
    }
}

static int whale_prof_one_shape(unsigned off)
{
    /* 8 >= the engine cap on shapes per site, so the count it returns is exact */
    const void *sh[8];

    {
        int n = (off != 0 && whale_prof_now != NULL)
            ? JS_WhaleProfShapes(whale_prof_now, off, sh, 8) : 0;

        /* negative means the site was observed and given up on - treat it as "not
           monomorphic", which is what the caller is asking */
        if (n < 0)
            n = 2;
        static int dbg;

        if (whale_dbg_env("WHALE_PROF_DBG") && dbg < 40) {
            int fa[WHALE_ATOM_MAX];
            int fn = whale_struct_fields(off, fa, WHALE_ATOM_MAX);
            int q;

            dbg++;
            fprintf(stderr, "[prof] lookup off=%u prof=%p -> n=%d%s fields=%d [",
                    off, whale_prof_now, n, (n == 1 ? " STABLE" : ""), fn);
            for (q = 0; q < fn; q++)
                fprintf(stderr, "%s%d", q ? "," : "", fa[q]);
            fprintf(stderr, "]\n");
        }
        /* generic mode never claims a single shape (forces the full-resolve
           fallback instead of the two-state fast path). */
        if (whale_generic_mode)
            return 0;
        return n == 1;
    }
}

/* Did the warm-up see exactly two shapes at this site (small polymorphic IC)?
   Two - not three or four (those go mega: the single-pair full resolve) and
   not zero/one (single-pair paths already cover those). Negative (given up)
   is not two. */
static int whale_prof_two_shapes(unsigned off)
{
    const void *sh[8];
    int n;

    if (off == 0 || whale_prof_now == NULL)
        return 0;
    n = JS_WhaleProfShapes(whale_prof_now, off, sh, 8);
    return n == 2;
}
static unsigned whale_prof_two_off;

/* Is this field access site safe to build a fixed layout on?

   Three answers, not two. A site the warm-up never reached returns 0 from the engine
   and is accepted here - its silence says nothing about the shape, and refusing it
   would discard objects that are in fact stable. A site observed holding one shape is
   accepted. A site observed holding several, or given up on by the recorder, comes
   back negative and is refused outright: that is the one case where the observation
   actively says the layout is not fixed. */
static int whale_prof_site_ok(unsigned off)
{
    const void *sh[8];
    int n;

    if (off == 0 || whale_prof_now == NULL)
        return 0;
    n = JS_WhaleProfShapes(whale_prof_now, off, sh, 8);
    if (whale_dbg_env("WHALE_PROF_DBG"))
        fprintf(stderr, "[site] off=%u n=%d %s\n", off, n,
                (n == 0 || n == 1) ? "ok" : "REFUSED");
    return n == 0 || n == 1;
}

/* =========================================================================
 * The general fallback: hand one instruction to the engine
 *
 * `goto out` abandons the whole function, which makes every new type or opcode
 * an all-or-nothing change. This is the alternative: push this instruction's
 * operands onto the frame's own operand stack, let the engine run that one
 * instruction (the JS_WhaleStep* services), and take the results back into the
 * double domain. The value representation stays what it is - only the handful
 * of values this instruction touches are converted.
 *
 * Returns 1 when the instruction was emitted and `*sp_io` advanced, 0 when it
 * cannot be. The caller's answer to 0 stays `goto out`: this widens what can be
 * lowered, it does not promise anything.
 *
 * 0 comes back when the opcode is not covered, when an operand is something the
 * operand stack cannot carry (an unboxed struct, or a value whose type the
 * generator lost track of), when the extra variables would not fit, and for
 * anything that is control flow - a branch the generated code did not emit
 * itself is not one it can follow.
 *
 * A result that is not a number deoptimises the call rather than being tracked
 * as an opaque value. The point of the fallback is to keep the function
 * compiling; a surprising type still belongs to the interpreter.
 * ========================================================================= */
/* What does the step path get back from this instruction?

   0 = a number - the only thing the early version could carry. Anything else was
       a run-time deopt, and a deopt retires the entry for good, so an opcode
       whose result is a string or an object could never be handed over at all;
   1 = a boolean, which the generator turns into 0/1 in the int domain - what a
       branch wants anyway, so it costs neither a slot nor a conversion;
   2 = an arbitrary JSValue, parked in an object slot and carried as WHALE_T_VAL.

   The class has to be decided at *compile* time, from the opcode alone: the
   generator writes a fixed type into cur[] and a later consumer relies on it.
   The early version justified that by claiming every class-2 opcode answers a
   non-number on every path, so a numeric consumer could never meet one. That is
   true of the push and iterator opcodes but not of the reads: get_array_el and
   get_field answer a number whenever the element or the field is one. Parking
   them is still sound because the slot holds the real JSValue, not a coerced
   copy: a consumer that wants a number goes through JS_WhaleStepPushSlot, which
   puts that JSValue back on the interpreter stack, and the value branches of
   typeof, arithmetic, comparison and the call-argument path accept it exactly
   as they accept anything else. A number carried as WHALE_T_VAL costs one extra
   slot move and answers the same thing. What class 2 actually requires is that
   the result *may* be an arbitrary JSValue - that is what makes the parking arm
   necessary instead of the numeric one. */
static int whale_step_out_kind(int op)
{
    switch (op) {
    case OP_push_this:
    case OP_special_object:
    case OP_undefined:
    case OP_push_atom_value:
    case OP_push_empty_string:
    case OP_get_field:
    case OP_get_field2:
    case OP_get_array_el:
    case OP_for_in_start:
    case OP_for_in_next:
    case OP_for_of_start:
    case OP_for_of_next:
    case OP_iterator_get_value_done:
    case OP_iterator_close:
    case OP_define_method_computed:
    case OP_define_class_computed:
    case OP_set_name_computed:
    case OP_check_brand:
    case OP_private_symbol:
    case OP_define_private_field:
    case OP_get_private_field:
    case OP_get_super:
    case OP_get_super_value:
    case OP_to_propkey:
    case OP_to_propkey2:
    case OP_init_ctor:
        return 2;
    case OP_is_undefined:
    case OP_is_null:
    case OP_is_undefined_or_null:
    case OP_typeof_is_function:
    case OP_typeof_is_undefined:
    case OP_in:
    case OP_instanceof:
        return 1;
    default:
        return 0;
    }
}

static int whale_step_is_control(int op)
{
    switch (op) {
    case OP_goto: case OP_goto8: case OP_goto16:
    case OP_if_false: case OP_if_false8:
    case OP_if_true: case OP_if_true8:
    case OP_gosub: case OP_ret:
    case OP_return: case OP_return_undef: case OP_return_async:
    case OP_throw: case OP_throw_error:
    case OP_catch: case OP_nip_catch:
    case OP_call: case OP_call0: case OP_call1: case OP_call2: case OP_call3:
    case OP_tail_call: case OP_tail_call_method:
    case OP_call_method: case OP_array_from: case OP_apply:
    case OP_call_constructor: case OP_iterator_call:
    case OP_eval: case OP_apply_eval: /* depend on the caller's live lexical frame */
        return 1;
    /* OP_for_in_start / for_of_start / for_in_next / for_of_next /
       iterator_get_value_done / iterator_close are deliberately NOT here: they
       are stack-to-stack engine calls with no branch of their own, so handing
       them over is the same as any other value instruction. */

    default:
        return 0;
    }
}

/* The iterator protocol opcodes whose operands are all opaque JSValues by
   definition. `for_of_next` pops [iter_obj, next, catch_offset] and pushes
   [value, done]; `iterator_close` pops the same three and pushes nothing;
   `for_of_start` pops the iterable and pushes the same three. None of these
   is a number or an index, so the "operand 1+ must be a number" rule does not
   apply to them. */
static int whale_step_proto_op(int op)
{
    switch (op) {
    case OP_for_of_start: case OP_for_of_next:
    case OP_iterator_close: case OP_iterator_get_value_done:
    /* Class / object construction: every operand is an object, a symbol or a
       function - never a number or an index. `define_method_computed` pops
       [obj, key, value], `define_class_computed` [field_name, parent, ctor],
       `add_brand` [this_obj, home_obj], `define_private_field`
       [obj, prop, value]. The same rule that exempts the iterator protocol
       applies: operand 1+ is not a value position. */
    case OP_define_method_computed:
    case OP_define_class_computed:
    case OP_set_name_computed:
    case OP_add_brand: case OP_check_brand:
    case OP_define_private_field:
    case OP_get_private_field: case OP_put_private_field:
    /* `in` and `instanceof` have an object on the right by definition - the
       key of an `in` is a string or a number, but the container it is tested
       against never is, and `instanceof`'s right operand is a constructor. */
    case OP_in: case OP_instanceof:
    /* `to_propkey2`'s second operand is the key of a computed write: a string
       or a symbol, never a number. */
    case OP_to_propkey2:
    /* `super.x` / `super[k]`: operand 1 is the home object and operand 2 the
       key, neither of which is ever a number. */
    case OP_get_super_value:
    /* `super.m()` compiles to get_super + push_atom_value + get_array_el: the
       key is a string atom, so the "operand 1+ must be a number" rule would
       refuse the very form a super call takes. A string key is a property
       name, not a value position. */
    case OP_get_array_el:
        return 1;
    default:
        return 0;
    }
}

/* A partial literal can contain both numeric columns and parked JSValues.
   In particular, value in a property descriptor can be any JSValue. */
static void whale_emit_defined_column(int os, int atom, int col)
{
    int vs = whale_str_vslot[col];

    if (vs >= 0) {
        wk(JS_WK_IF); wt('('); wt_arr("sp", col); wt_op(JS_OP_EQ); wt_int(2); wt(')'); wt('{');
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineValue"); wt('(');
        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(','); wt_int(vs);
        wt(')'); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}'); wt('}'); wk(JS_WK_ELSE);
    }
    wk(JS_WK_IF); wt('('); wt_arr("sp", col); wt(')'); wt('{');
    wk(JS_WK_IF); wt('('); wt('!');
    wt_id(whale_col_bool[col] ? "JS_WhaleObjDefineBool" : "JS_WhaleObjDefineNum");
    wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(atom); wt(',');
    if (whale_col_bool[col]) { wt('('); wk(JS_WK_INT); wt(')'); }
    wt_col(col); wt(')'); wt(')');
    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}'); wt('}');
}

typedef struct {
    int target;
    int slot;
} WhaleHandler;

/* An operation that threw must never be replayed. Transfer the pending
   exception to the current catch slot, or propagate it to the caller. */
static void whale_emit_pending_exception(const WhaleHandler *handler)
{
    if (handler) {
        wt_id("JS_WhaleObjSlot"); wt('('); wt_id("ctx"); wt(',');
        wt_int(handler->slot); wt(',');
        wt_id("JS_WhaleTakeException"); wt('('); wt_id("ctx"); wt(')');
        wt(')'); wt(';');
        wk(JS_WK_GOTO); wt_slot("L", handler->target); wt(';');
    } else {
        wt('*'); wt_id("deopt"); wt('='); wt_int(2); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';');
    }
}

/* All three operands are already JSValues. Passing copies through the step
   stack preserves the key and the value returned by an assignment. */
static int whale_parked_assignment(const whale_ty_t *stack, int sp)
{
    return sp >= 3 && WHALE_IS_SLOT(stack[sp - 3]) &&
           WHALE_IS_VAL(stack[sp - 2]) && WHALE_IS_SLOT(stack[sp - 1]);
}

static int whale_step_emit(int op, int pos, int *sp_io, whale_ty_t *cur, int var_count,
                           int stack_size, const WhaleHandler *handler)
{
    int n_pop = 0, n_push = 0, i, sp = *sp_io, fm;
    int sink0 = JS_WhaleTokSinkLen();
    int dbg = whale_dbg_env("WHALE_STEP_DBG");

    /* Bisect switch: WHALE_STEP_OFF=<opcode> refuses that one opcode, so a single
       hand-over can be turned off without touching the rest. It is how "object in
       a value position" was isolated, and it stays for the next one.
       (Diagnostic: debug builds only.) */
#ifdef WHALE_DEBUG
    {
        const char *off = getenv("WHALE_STEP_OFF");

        if (off && atoi(off) == op)
            goto whale_step_refuse;
    }
#endif

    if (whale_step_is_control(op) || !JS_WhaleStepCovers(op)) {
        if (dbg)
            fprintf(stderr, "[emit] pos=%d op=%d REFUSE not-covered\n", pos, op);
        goto whale_step_refuse;
    }
    JS_WhaleOpArity(op, &n_pop, &n_push);
    if (n_pop < 0 || n_push < 0 || n_pop > sp || n_push > 8) {
        if (dbg)
            fprintf(stderr, "[emit] pos=%d op=%d REFUSE arity np=%d nu=%d sp=%d\n",
                    pos, op, n_pop, n_push, sp);
        goto whale_step_refuse;
    }
    for (i = 0; i < n_pop; i++) {
        int t = cur[var_count + sp - n_pop + i];

        /* Operand 0 of a property access is its receiver, and a parked object is
           exactly what that wants to be. Operand 1+ used to be refused when it was
           not a number, because `out[i] = t` was said to generate code TinyCC would
           not parse where `out[i] = 3` was fine.

           That is not what is happening. With the rule off, TinyCC accepts the
           generated code and the failure is a run-time access violation once the
           first call has returned - no compile error at all. See
           notes/whale-step-repro.md. The rule stays default-on while that is being
           found; WHALE_VALUE_OBJ=1 turns it off, which is how the reproducer is
           reached without editing this file.

           The iterator protocol is the one place where every operand is opaque by
           definition: `for_of_next` pops `[iter_obj, next, catch_offset]` and
           `iterator_close` the same three. None of them is a number, none of them
           is an index, and all three travel through JS_WhaleStepPushSlot exactly
           like operand 0 does. Refusing them here is what kept every `for (v of
           arr)` loop interpreted. */
        if (i > 0 && !whale_type_is_num(t) && !whale_dbg_env("WHALE_VALUE_OBJ") &&
            !whale_step_proto_op(op) &&
            !(op == OP_put_array_el && whale_parked_assignment(cur + var_count, sp))) {
            if (dbg)
                fprintf(stderr, "[emit] pos=%d op=%d REFUSE object in value "
                        "position slot=%d t=%d\n", pos, op, sp - n_pop + i, t);
            goto whale_step_refuse;
        }
        if (!whale_type_is_num(t) && !WHALE_IS_SLOT(t) && !WHALE_IS_STRUCT(t)) {
            if (dbg)
                fprintf(stderr, "[emit] pos=%d op=%d REFUSE type slot=%d t=%d\n",
                        pos, op, sp - n_pop + i, t);
            goto whale_step_refuse;
        }
    }
    /* A struct operand is not a JSValue yet: it is frame columns. The step path
       hands the operand to the engine through JS_WhaleStepPushSlot, which needs
       a real object in an object slot - so the columns have to be materialised
       first. `{ [k]() {} }` is the shape: the object literal is laid out as a
       struct, then define_method_computed wants it as a JSValue.

       Materialising into one slot per operand, reusing a slot the function
       already allocated for this purpose when there is one. */
    for (i = 0; i < n_pop; i++) {
        int k = sp - n_pop + i;
        int t = cur[var_count + k];
        int ms, m, ncol;

        if (!WHALE_IS_STRUCT(t))
            continue;
        if (whale_str_obj_slot < 0) {
            if (whale_objs >= WHALE_CALL_BASE)
                goto whale_step_refuse;
            whale_str_obj_slot = whale_objs++;
        }
        ms = whale_str_obj_slot;
        ncol = whale_slot_n[WHALE_STRUCT_SLOT(t)];
        if (ncol <= 0 || ncol > WHALE_ATOM_MAX)
            goto whale_step_refuse;
        {
            int mfm = fold_mark();

            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
            wt_id("ctx"); wt(','); wt_int(ms); wt(')'); wt(')');
            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
            for (m = 0; m < ncol; m++) {
                int col = whale_slot_base[WHALE_STRUCT_SLOT(t)] + m;
                int atom = whale_slot_atoms[WHALE_STRUCT_SLOT(t)][m];

                wk(JS_WK_IF); wt('('); wt_arr("sp", col); wt(')'); wt('{');
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineNum");
                wt('('); wt_id("ctx"); wt(','); wt_int(ms); wt(',');
                wt_int(atom); wt(','); wt_col(col); wt(')'); wt(')');
                wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                wt('}');
            }
            fold_commit(mfm);
        }
        cur[var_count + k] = WHALE_OBJ_T(ms);
    }
    /* room for the variables this names: one per operand that still needs a
       materialisation, one per result. The canonical tail (WHALE_VSER_MAX + k)
       is only ever written by fold_materialize_live, which runs outside this
       emitter, so the bound here is the fresh-name region alone. */
    if (whale_vserial + n_pop + n_push >=
        stack_size + WHALE_INLINE_EXTRA + WHALE_VTAIL(whale_gen_len)) {
        if (dbg)
            fprintf(stderr, "[emit] pos=%d op=%d REFUSE vserial %d\n", pos, op,
                    whale_vserial);
        goto whale_step_refuse;
    }

    /* The numeric operands have to be in variables before the pushes are
       emitted: fold_materialize emits a statement of its own, which cannot land
       in the middle of a call. */
    for (i = 0; i < n_pop; i++) {
        int k = sp - n_pop + i;

        if (whale_type_is_num(cur[var_count + k]))
            fold_materialize(k);
    }
    /* The mark is taken *after* the materialisations, not before: each of them
       commits its own range into the output, and the sink keeps that range - so
       a commit from a mark taken earlier copies it a second time. That is the
       duplicated statement the report saw:
           _wsv[1] = ((_wsv[0])), _wsv[2] = (0);      <- the real one
           _wsv[1] = ((_wsv[0]));                    <- re-copy
           , _wsv[2] = (0);                          <- re-copy, stray comma
       The stray comma is there because the continuation's `,` is pushed into the
       sink too. */
    fm = fold_mark();
    for (i = 0; i < n_pop; i++) {
        int k = sp - n_pop + i;
        int t = cur[var_count + k];

        wk(JS_WK_IF); wt('('); wt('!');
        if (whale_type_is_num(t)) {
            wt_id("JS_WhaleStepPushNum"); wt('('); wt_id("ctx"); wt(','); wt_int(i);
            wt(','); fold_inline(k); wt(')');
        } else {
            wt_id("JS_WhaleStepPushSlot"); wt('('); wt_id("ctx"); wt(','); wt_int(i);
            wt(','); wt_int(WHALE_SLOT(t)); wt(')');
        }
        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_pop); wt(')'); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    }
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStepRun"); wt('('); wt_id("ctx");
    wt(','); wt_int(pos); wt(','); wt_int(n_pop); wt(','); wt_int(n_push); wt(')'); wt(')');
    wt('{');
    wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_pop); wt(')'); wt(';');
    if (op == OP_to_propkey || op == OP_to_propkey2 || op == OP_put_array_el ||
        op == OP_in) {
        whale_emit_pending_exception(handler);
    } else {
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';');
    }
    wt('}');
    for (i = 0; i < n_push; i++) {
        int k = sp - n_pop + i, nm, kind = whale_step_out_kind(op);

        if (kind == 2) {
            /* Not a number: park it in an object slot and carry it as an opaque
               value. Requesting the slot can only fail when the function has
               none left, and then refusing at compile time is the honest
               answer - a run-time deopt would retire the entry for good. */
            int os;

            if (whale_objs >= WHALE_CALL_BASE)
                goto whale_step_refuse;
            os = whale_objs++;
            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStepOutSlot"); wt('(');
            wt_id("ctx"); wt(','); wt_int(i); wt(','); wt_int(os); wt(')'); wt(')');
            wt('{');
            wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_push); wt(')'); wt(';');
            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
            cur[var_count + k] = WHALE_VAL_T(os);
            whale_vmat[k] = 1;
            continue;
        }
        if (kind == 1) {
            /* A boolean: 0/1 in the int domain, no slot and nothing to convert. */
            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStepOutIsBool"); wt('(');
            wt_id("ctx"); wt(','); wt_int(i); wt(')'); wt(')'); wt('{');
            wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_push); wt(')'); wt(';');
            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
            nm = whale_vserial++;
            wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
            wt_id("JS_WhaleStepOutBool"); wt('('); wt_id("ctx");
            wt(','); wt_int(i); wt(')'); wt(';');
            whale_vname[k] = nm;
            whale_vmat[k] = 1;
            cur[var_count + k] = WHALE_T_BOOL;
            continue;
        }
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStepOutIsNum"); wt('(');
        wt_id("ctx"); wt(','); wt_int(i); wt(')'); wt(')'); wt('{');
        wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_push); wt(')'); wt(';');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
        nm = whale_vserial++;
        wt_arr("v", nm); wt('='); wt_id("JS_WhaleStepOutNum"); wt('('); wt_id("ctx");
        wt(','); wt_int(i); wt(')'); wt(';');
        whale_vname[k] = nm;
        whale_vmat[k] = 1;   /* it is a real variable now */
        cur[var_count + k] = WHALE_T_NUM;
    }
    if (n_push > 0) {
        wt_id("JS_WhaleStepClear"); wt('('); wt_id("ctx"); wt(','); wt_int(n_push); wt(')'); wt(';');
    }
    fold_commit(fm);
    sp += n_push - n_pop;
    *sp_io = sp;
    return 1;

  whale_step_refuse:
    /* Nothing this attempt emitted may survive: the caller may try another way
       of lowering the same instruction, and a partial statement would then be
       committed by whatever comes next (measured: `0` before an `if`, and a
       label emitted twice - "duplicate label 'L28'"). */
    JS_WhaleTokSinkTruncate(sink0);
    return 0;
}
/* Was every field-access site in this function observed holding a single shape?
   If so, the objects those sites touch have a settled layout. A function with no
   sites at all answers no: nothing was observed, so nothing is settled. */
static int whale_sites_mono(const int *sites, int nsites)
{
    int i;

    if (nsites == 0)
        return 0;
    for (i = 0; i < nsites; i++)
        if (!whale_prof_site_ok((unsigned)sites[i]))
            return 0;
    return 1;
}

/* Frequency gate: like mono, but a polymorphic site (up to 4 shapes, the
   recorder's cap) is accepted instead of refused. The layout then keeps only
   the attributes seen often enough (see whale_layout_from_sites) and the rest
   fall back to the dynamic map - which already exists for exactly this. An
   explicitly disqualified site (negative) still refuses, as does an empty
   site list. */
static int whale_sites_freq(const int *sites, int nsites)
{
    const void *sh[8];
    int i, n;

    if (nsites == 0)
        return 0;
    for (i = 0; i < nsites; i++) {
        if (sites[i] == 0 || whale_prof_now == NULL)
            return 0;
        n = JS_WhaleProfShapes(whale_prof_now, (unsigned)sites[i], sh, 8);
        if (n < 0 || n > WHALE_PROFILE_SHAPES)
            return 0;
    }
    return 1;
}

/* Emit `whale_jit_core_<n>(a0..a5)` - or, when the direct emitter produced this
   core as machine code, `whale_wwx64_call(id, a0..a5)`.

   The call sites do not care which: both take the same six arguments in the
   same order, which is the whole reason the two halves share one ABI. The
   dispatcher is a host function (registered like every other helper), so TinyCC
   resolves it the ordinary way - a direct function pointer registered with
   tcc_add_symbol() is not an option, because TCC re-bases added symbols whose
   value looks section-bound on the next relocate (measured: +0x1000, the
   buffer-move delta), which turns a live pointer into a stale one.

   `addr_mask` says which of the six are passed by address: bit 0 is a0. The
   two call sites differ here - the self-recursive one passes `&_dd`/`&_cref`,
   the engine entry passes `deopt` (already a pointer) and `&_ret` - so the
   shape cannot be baked into the helper. */
static void wt_core_call(const char *a0, const char *a1, const char *a2,
                         const char *a3, const char *a4, const char *a5,
                         unsigned addr_mask)
{
    const char *args[6];
    int i;

    args[0] = a0; args[1] = a1; args[2] = a2;
    args[3] = a3; args[4] = a4; args[5] = a5;
    if (whale_core_is_native) {
        wt_id("whale_wwx64_call"); wt('('); wt_int(whale_core_native_id); wt(',');
    } else {
        wt_id(whale_core_name); wt('(');
    }
    for (i = 0; i < 6; i++) {
        if (i)
            wt(',');
        if (addr_mask & (1u << i))
            wt('&');
        wt_id(args[i]);
    }
    wt(')');
}

/* An iterator may be its own source. A numeric guard on the back edge
   cannot restart it after next() consumed a value. Keep accumulators as
   JSValues across the loop, including on the zero-iteration path. A pure
   increment/decrement counter can stay in the numeric representation. */
static int whale_park_iterator_locals(int body, int var_count,
                                      whale_ty_t *cur, int *loc_slot)
{
    local_flush_all(var_count);
    whale_comma_close();
    for (int k = 0; k < var_count; ++k) {
        if (!(whale_loop_written[(size_t)body * var_count + k] & WHALE_WRITE_VALUE)
            || !whale_type_is_num(cur[k]))
            continue;
        if (cur[k] == WHALE_T_BOOL)
            return 0; /* JS_WhaleObjSlotNum would turn true into 1 */
        if (loc_slot[k] < 0) {
            if (whale_objs >= WHALE_CALL_BASE)
                return 0;
            loc_slot[k] = whale_objs++;
        }
        whale_ty_t value = WHALE_VAL_T(loc_slot[k]);
        if (!whale_backedge_convert(k, value, cur[k]))
            return 0;
        cur[k] = value;
    }
    return 1;
}

static int whale_jit_gen(JSContext *ctx, const JSWhaleFuncInfo *info,
                         int *offline_start)
{
    whale_prof_now = info->prof;
    /* Generic (unspecialized) mode: force every speculation summary down so
       the function compiles to the fallback shape (full-resolve IC, generic
       objects, double loop) instead of bailing to the interpreter. Driven by
       the version table (info->generic) or forced via WHALE_GENERIC. */
    whale_generic_mode = (info->generic != 0) ||
        (whale_dbg_env("WHALE_GENERIC") != 0);
    /* A linear disassembly, as opcode numbers and offsets. The generator's own view
       of the bytecode is the only one that matters when a case is refused, and
       reading it back out of the switch is guesswork. */
    if (whale_dbg_env("WHALE_OP_DBG")) {
        int k = 0;

        fprintf(stderr, "[consts] if_false8=%d if_true8=%d goto8=%d if_false=%d goto=%d catch=%d throw=%d put_field=%d get_field=%d get_field2=%d mod=%d\n",
                OP_if_false8, OP_if_true8, OP_goto8, OP_if_false, OP_goto, OP_catch, OP_throw,
                OP_put_field, OP_get_field, OP_get_field2, OP_mod);
        fprintf(stderr, "[ops] len=%d:", info->byte_code_len);
        while (k < info->byte_code_len && k < 60) {
            int o = info->byte_code[k];
            int s = whale_op_size_of(o);

            fprintf(stderr, " %d:%s", k, whale_op_name(o));
            if (s <= 0)
                break;
            k += s;
        }
        fprintf(stderr, "\n");
    }
    /* Full bytecode listing under WHALE_JIT_DUMP=2: when a unit fails to
       compile, the opcode stream is what identifies the construct - the label
       name in the parser's complaint only says which slot of the output. */
    if (getenv("WHALE_JIT_DUMP") && atoi(getenv("WHALE_JIT_DUMP")) >= 2) {
        int k = 0;

        fprintf(stderr, "[ops] len=%d:", info->byte_code_len);
        while (k < info->byte_code_len) {
            int o = info->byte_code[k];
            int s = whale_op_size_of(o);

            fprintf(stderr, " %d:%s", k, whale_op_name(o));
            if (s <= 0)
                break;
            k += s;
        }
        fprintf(stderr, "\n");
    }
    /* The loops the compiler gave us. Printed here so the generator side of the
       hand-over can be checked without emitting anything yet. */
    if (whale_dbg_env("WHALE_LOOP_DBG") && info->loop_count > 0) {
        int li;

        fprintf(stderr, "[gen-loops] blen=%d count=%d:", info->byte_code_len,
                info->loop_count);
        for (li = 0; li < info->loop_count; li++)
            fprintf(stderr, " {head=%d back=%d exit=%d cond=%d}",
                    info->loops[li].head, info->loops[li].back,
                    info->loops[li].exit, info->loops[li].kind);
        fprintf(stderr, "\n");
    }
    /* What JS_UNDEFINED actually looks like, measured rather than assumed. The tag
       value, the word boundaries and the width are all things to read off the engine,
       and guessing them has already cost several rounds. */
    if (whale_dbg_env("WHALE_UNDEF_DBG")) {
        static int once;
        union { JSValue v; unsigned char b[16]; } u;
        int q;

        if (!once) {
            once = 1;
            memset(&u, 0, sizeof u);
            u.v = JS_UNDEFINED;
            fprintf(stderr, "[undef] sizeof(JSValue)=%d bytes:", (int)sizeof(JSValue));
            for (q = 0; q < (int)sizeof(JSValue) && q < 16; q++)
                fprintf(stderr, " %02x", u.b[q]);
            fprintf(stderr, "  <- JS_UNDEFINED\n");
            memset(&u, 0, sizeof u);
            u.v = JS_NULL;
            fprintf(stderr, "[undef]                  ");
            for (q = 0; q < (int)sizeof(JSValue) && q < 16; q++)
                fprintf(stderr, " %02x", u.b[q]);
            fprintf(stderr, "  <- JS_NULL\n");
            memset(&u, 0, sizeof u);
            u.v = JS_MKVAL(JS_TAG_FLOAT64, 7);
            fprintf(stderr, "[undef]                  ");
            for (q = 0; q < (int)sizeof(JSValue) && q < 16; q++)
                fprintf(stderr, " %02x", u.b[q]);
            fprintf(stderr, "  <- a float64\n");
        }
    }
    /* WHALE_JIT_DUMP identifies a compilation by arg_count/var_count/byte length,
       which is enough to tell one JS function from another: in objfields, make() is
       0/0 and run() is 1/1. The generated names (whale_jit_fn_N) are sequence
       numbers and say nothing about which function they are. */
    if (whale_dbg_env("WHALE_JIT_DUMP"))
        fprintf(stderr, "[gen] argc=%d varc=%d len=%d prof=%p\n",
                info->arg_count, info->var_count, info->byte_code_len, info->prof);
    whale_gen_self_ref = 0;
    whale_gen_nat = 0;          /* decided once the body has been lowered */
    whale_core_is_native = 0;

    /* The x86-64 direct emitter gets first refusal on the numeric core. It
       produces that half as machine code straight from the bytecode; the
       wrapper below still goes through TinyCC. When it declines (a shape
       outside the numeric subset) the generator emits the core as before and
       everything is on the old path - correctness never depends on it.

       The gate here is deliberately narrower than the emitter's own walk.
       That walk accepts closure-cell reads (WN_CREF), but a function whose
       cells can hold anything other than the recursive self-reference has
       failed under it: `jit-fclosure-return.js` returned "function" where a
       number belonged, and `jit-many-closures.js` faulted outright. Until
       those are fixed the emitter is only trusted for functions with no
       closure traffic at all, which is the shape it was written for and the
       shape every perftest case has. */
    whale_selfjump_tgt = -1;
    whale_last_atom_slot = -1;  /* reset per compile: slots are reused */
    whale_last_atom = -1;
    whale_const_kind = WHALE_CONST_NONE;
    whale_const_atom = -1;
    whale_const_slot = -1;
    {
        static int once;
        if (!once && whale_dbg_env("WHALE_JIT_DUMP")) {
            once = 1;

            fprintf(stderr, "whale jit op ids: get_var_ref0=%d add=%d invalid=%d count=%d temp_start=%d temp_end=%d\n",
                    OP_get_var_ref0, OP_add, OP_invalid, OP_COUNT, OP_TEMP_START, OP_TEMP_END);
        }
    }
    const uint8_t *pc = info->byte_code;
    int len = info->byte_code_len;

    whale_gen_len = len;
    int var_count = info->var_count;
    int stack_size = info->stack_size;
    /* fold_materialize() checks the `v[]` bound against this; it cannot see the
       local. Set before anything can materialise. */
    whale_gen_stack_size = stack_size;
    int arg_count = info->arg_count;
    /* An inlined callee's operand stack lives above the caller's: at the call
       site the caller's sp already sits at func_slot + 1 + argc, so a body that
       pushes even one temporary would run past stack_size. The extra room is
       generator-side only (cur[]/whale_vexpr[]): the generated code keeps every
       value in C doubles and never touches the JS operand stack, so the frame
       the engine allocates does not have to grow. */
    int state_len = var_count + stack_size + WHALE_INLINE_EXTRA + 1; /* +1: sp */
    /* Before the pre-scan, which is what fills these in: clearing them later
       (fold_begin runs further down) would wipe what it found. */
    memset(whale_loc_fn, 0xff, sizeof(whale_loc_fn));
    memset(whale_loc_fn, 0xff, sizeof(whale_loc_fn));
    memset(whale_slot_fn, 0xff, sizeof(whale_slot_fn));
    memset(whale_slot_this, 0, sizeof(whale_slot_this));
    whale_uses_arguments = 0;
    int pos, i, sp, ret = 0, tail_mark;
    uint8_t *targets = NULL, *seen = NULL, *args_used = NULL;
    whale_ty_t *snap = NULL, *cur = NULL;
    uint8_t *args_obj = NULL;   /* per argument: read as the object of a field access */
    uint8_t *args_arr = NULL;   /* per argument: read as an array (length/index) */
    /* Per argument: is it *only* ever used as a field value? `props` in
       `createElement(type, props)` is stored into the literal and never touched
       again, so its tag is unknown and it must travel as an opaque value.
       `type` in the same function is stored *and* used in `v + 1`, so it has to
       be a double - that distinction is args_val vs args_num. */
    uint8_t *args_val = NULL;
    /* This argument is assigned somewhere in the body, and the stored value is
       not one the numeric path can name - so it has to be parked. */
    uint8_t *args_written = NULL;
    uint8_t *args_num = NULL;   /* per argument: used in an arithmetic/compare op */
    int *arg_obj_slot = NULL;   /* per argument: the slot it travels in, or -1 */
    int *loc_slot = NULL;       /* per local: its own slot when it is reassigned */
    int *loop_back = NULL;      /* per position: the backward jump that closes it */
    /* Loop rotation: the scanner state of the interrupted scan, one row per
       nesting level (see the top of the main loop). */
    whale_ty_t *whale_rot_saved = NULL;
    uint8_t var_ref_used[WHALE_VR_MAX] = { 0 };
    uint8_t var_ref_val[WHALE_VR_MAX] = { 0 };   /* closure reading: the slot is read as a value */
    uint8_t var_ref_rw[WHALE_VR_MAX] = { 0 };    /* any value read or write: the slot gets a pval */
    /* A slot the body itself writes (put_var_ref / set_var_ref). Its value can
       change during the call, so the prologue's one-time park of the cell is
       stale for every read after the write - the read has to fetch the cell at
       the point of use. A module body defines `function f(){}` into a closure
       slot it then calls in a loop; parking at entry read undefined and the
       compiled loop called undefined ("not a function"). */
    uint8_t var_ref_written[WHALE_VR_MAX] = { 0 };
    unsigned *assign_cnt = NULL;   /* weighted access count */
    int unreachable = 0;
    int ret_is_bool = -1;
    /* Every exit is `return;` - the empty body, `return;`, and the noop
       callbacks a front end hands to libraries. Those return undefined, which
       is not a number, so the entry wrapper must not box `_r`. Kept separate
       from ret_is_bool because the two shapes cannot mix (see OP_return). */
    int ret_is_undef = 0;
    /* The function has both `return;` and `return <value>` - the usual
       `function (err) { if (err) return; doWork(); }` shape. Neither the double
       return nor the single-shape wrapper can carry two result kinds, so both
       travel through ret_obj, which is already the out-parameter for object
       returns. Decided by a pre-scan because the first return arm is emitted
       before the last one is seen. */
    int ret_mixed = 0;
    /* object slots handed out (each new object takes one) and object-property
       cache pairs. File-scope, shared with the inliner - see their declaration;
       reset here, which is what makes one compile independent of the last. */
    whale_objs = 0;
    whale_objs_hi = 0;
    whale_fields = 0;
    int whale_objs_prev = 0;   /* WHALE_SLOT_DBG: slot cursor before the last op */
    int whale_has_call = 0; /* a call clobbers registers, so no pinning then */
    int whale_has_array = 0; /* typed-array element access: keep its cache group */
    int whale_shape_stable = 0; /* object shapes cannot change after this point */
    int whale_ret_obj = 0;      /* the function can return an array or object */
    int whale_def_atoms[WHALE_ATOM_MAX];
    int whale_put_atoms[WHALE_ATOM_MAX];
    int whale_def_atoms_n = 0;
    int whale_put_atoms_n = 0;
    /* Loop-level stability (notes <114>): per-head flag, 1 when the loop body
       itself adds no property (every in-body put hits the define set plus
       pre-loop puts) and holds no call. Lets a loop go stable even when a
       pre-loop store (e.g. `o.r = 0` before the loop) kills the function
       level. Indexed by head like loop_back[]; allocated/freed with it. */
    uint8_t *whale_loop_stable = NULL;
    int whale_loop_predef[WHALE_ATOM_MAX];
    int whale_loop_predef_n = 0;
    int whale_call_pos[WHALE_CALL_MAX];
    int whale_call_n = 0;
    WhaleHandler whale_handlers[WHALE_CATCH_MAX];
    const WhaleHandler *handler;
    int whale_catch_depth = 0;
    /* `gosub` sites: where the finally block is and where each returns to. The
       interpreter carries the return address as a JS int on the operand stack - a
       value this generator cannot hold - so each site gets a compile-time id and
       the matching `ret` dispatches on it. */
    int whale_gs_pos[WHALE_GS_MAX];
    int whale_gs_tgt[WHALE_GS_MAX];
    int whale_gs_ret[WHALE_GS_MAX];
    int whale_gs_n = 0;
    /* every field access site in this function, as the offset the profile table is
       keyed by (opcode offset + 1). The candidate test is asked at the FUNCTION
       level - "was every field access here observed monomorphic" - rather than per
       object, because both cases with a measurement behind them build exactly one
       object, and per-object would need a provenance array kept in step with cur[]
       and snapshotted at every jump target. */
    int whale_field_sites[WHALE_ATOM_MAX];
    int whale_field_sites_n = 0;
    /* The atoms each OP_object literal defines, in definition order, keyed by the
       OP_object's bytecode position. A function that builds several different
       literals (`q = {a}`, `p = {b, q}`, `v = {c, p}`) used to lay every one of
       them out against the union of all field-access shapes - nine columns for
       the four-level nest - and then clear all nine per literal per iteration.
       That was 55 presence stores and 90 zero stores per trip in d5, which cost
       1807ms against node's 7ms for identical arithmetic.

       A literal's own define_field set is the honest layout for it: the columns
       it does not assign are ones it can never read back, so the presence flag
       and the zeroing for them are pure waste. This array is filled in pass 1
       (whale_def_atoms above already collected the function-wide set; this keeps
       the per-literal split). */
    int whale_obj_atoms_n[WHALE_JIT_MAX_SLOTS];
    int whale_obj_atoms[WHALE_JIT_MAX_SLOTS][WHALE_ATOM_MAX];
    int whale_obj_pos[WHALE_JIT_MAX_SLOTS];
    int whale_obj_end[WHALE_JIT_MAX_SLOTS];   /* just past the last define */
    int whale_obj_atoms_cnt = 0;
    /* Fused literal build for an object that ESCAPES.

       `{a: i, b: i+1}` stored into an array or handed to a call cannot stay in
       frame columns, so it becomes a real object. That used to cost one helper
       call per field - ObjNew, then DefineNum per field. Measured on a
       two-field literal in a loop: 146ms per 2M iterations against 28ms with
       the object built once outside the loop, for identical arithmetic; the
       helper calls are the whole difference.

       The field set is a compile-time constant and every field here is a
       double, so the whole literal becomes ONE call to JS_WhaleObjBuild with
       the values staged in a C array. The atom list goes through `_wsc.wa`,
       which the struct path already owns. -1 means no build is pending. */
    int whale_build_pending = -1;      /* object slot, or -1 */
    int whale_build_expect = 0;        /* defines this literal has */
    int whale_build_n = 0;
    int whale_build_atoms[WHALE_ATOM_MAX];
    /* Bit k set when staged field k is a comparison result - the helper has to
       box it as a JS boolean rather than a number. */
    unsigned whale_build_bool = 0;
    /* The layout of an unboxed struct: which atom sits in which column, plus the
       object slot index it was laid out for. Filled when OP_object creates one, read
       by every field access on that slot.
       These four are file-level statics (like whale_objs/whale_fields below):
       whale_inline_body lays out and reads an inlined callee's object too, and
       it is a separate function. Reset at the top of the emit pass. */
    int whale_str_slot = -1;
    /* pool index per layout column, sized for the whole pool (L* and M*) */
    int whale_str_L[WHALE_ATOM_MAX * 2];
    /* Per closure slot: the object slot its value is parked in, or -1. Filled
       in the prologue for the slots this reading reads as values.

       WHALE_VR_MAX wide, not 4: a `get_var_ref_5` is an ordinary
       `get_var_ref` with a 16-bit operand, so the index space is the whole
       closure_var_count. Four was a real limit that refused most real modules -
       every CommonJS wrapper is `function (exports, require, module, __filename,
       __dirname)`, five captured names, so the module body itself never
       compiled. Raising the tables costs a few hundred bytes of stack here and
       nothing in the generated code: the prologue only emits the slots
       var_ref_rw/var_ref_val actually name. */
    int whale_vr_slot[WHALE_VR_MAX];
    /* Speculative inline of a closure-slot call target: the function the slot
       held at compile time, its info, and the guard-table index. */
    void *whale_vr_fn[WHALE_VR_MAX] = { 0 };
    int whale_vr_expect_slot[WHALE_VR_MAX];
    JSWhaleFuncInfo whale_vr_info[WHALE_VR_MAX] = { 0 };
    /* One bit per object slot: 63 slots do not fit an unsigned, and
       `1u << 32` is undefined behaviour rather than a wide shift. */
    uint64_t whale_plain_slots = 0;
    int prev_op;    /* the opcode before the current one, in the scan pass */
    /* The one object slot this layout is materialised into when it has to become a
       real JSValue - as a call argument, say. One slot, not one per materialisation
       site: two sites reaching the same jump target would otherwise carry different
       slot numbers, meet as different types and merge to UNKNOWN, which throws the
       whole function away. That is exactly what happened to immutable_update. */
    /* (whale_str_obj_slot is file scope - see its declaration.) */

    /* The is_normal gate used to be absolute, which cost every top-level
       module script: a module's `<eval>` is `func_kind = JS_FUNC_ASYNC`
       (quickjs.c:42807) even when it contains no `await` at all, so all 26
       perftest scripts were refused and reported as failed compilations.

       The flag is about the *frame*, not about async-ness: what the generator
       cannot compile is a function whose bytecode is a suspension state
       machine, because that bytecode jumps into the middle of itself on
       resume and holds its state in the frame. A script with no suspension
       opcode is an ordinary straight-line body that happens to end in
       OP_return_async, and this is exactly the check for that.

       Scanning rather than trusting the kind keeps the refusal precise: any
       real `await`/`yield` anywhere keeps the function on the interpreter,
       and so does any opcode whose arity the walk cannot decode. */
    if (!info->is_normal) {
        int q = 0, suspend = 0;

        while (q < info->byte_code_len) {
            int o = info->byte_code[q];
            int sz = whale_op_size_of(o);

            if (sz <= 0 || q + sz > info->byte_code_len)
                { suspend = 1; break; }
            if (o == OP_await || o == OP_yield || o == OP_yield_star ||
                o == OP_async_yield_star || o == OP_initial_yield ||
                o == OP_for_await_of_start)
                { suspend = 1; break; }
            q += sz;
        }
        if (suspend) {
            if (getenv("WHALE_JIT_DUMP"))
                fprintf(stderr, "[gen] refused: not a normal function\n");
            return 0;
        }
    }
    if (stack_size < 0 || stack_size > WHALE_JIT_MAX_STACK) {
        if (getenv("WHALE_JIT_DUMP"))
            fprintf(stderr, "[gen] refused: stack_size=%d\n", stack_size);
        return 0;
    }
    /* Same bound for the locals: several tables below are indexed by local
       number (whale_loc_fn, whale_lo_c, whale_int_mirror, whale_loop_heat, the
       per-local object flags), and every one of them is WHALE_JIT_MAX_SLOTS
       wide. A function with more locals than that used to be accepted and then
       wrote past the end of those statics - a corruption whose symptom depended
       on what the linker had placed after them, which is why the same script
       could pass in one build and fail in the next. */
    if (var_count < 0 || var_count > WHALE_JIT_MAX_SLOTS) {
        if (getenv("WHALE_JIT_DUMP"))
            fprintf(stderr, "[gen] refused: var_count=%d\n", var_count);
        return 0;
    }
    /* The closure-slot tables below (whale_vr_slot/_fn/_info, the _p cells) are
       WHALE_VR_MAX entries wide, so a function that can name a further enclosing
       variable is refused. The bound is closure_var_count - the get_var_ref index
       space - NOT var_ref_count, which counts the function's own locals its
       children captured. Checking the wrong one let a function with var_ref_count
       0 and six captured variables through: the generator then read
       whale_vr_info[4] and emitted `_p4` for a cell it never declared.

       This used to be 4, which refused every CommonJS module wrapper (five
       captured names) and every three-deep closure - a large part of the reason
       the JIT coverage looked like zero on real projects. */
    if (info->closure_var_count > WHALE_VR_MAX) {
        if (getenv("WHALE_JIT_DUMP"))
            fprintf(stderr, "[gen] refused: closure_var_count=%d\n",
                    info->closure_var_count);
        return 0;
    }

    targets = calloc(1, len + 1);
    seen = calloc(1, len + 1);
    snap = calloc((size_t)(len + 1), (size_t)state_len * sizeof(whale_ty_t));
    cur = calloc(1, (size_t)state_len * sizeof(whale_ty_t));
    args_used = calloc(1, arg_count > 0 ? arg_count : 1);
    args_obj = calloc(1, arg_count > 0 ? arg_count : 1);
    args_arr = calloc(1, arg_count > 0 ? arg_count : 1);
    args_val = calloc(1, arg_count > 0 ? arg_count : 1);
    args_written = calloc(1, arg_count > 0 ? arg_count : 1);
    args_num = calloc(1, arg_count > 0 ? arg_count : 1);
    arg_obj_slot = malloc(sizeof(int) * (arg_count > 0 ? arg_count : 1));
    loc_slot = malloc(sizeof(int) * (var_count > 0 ? var_count : 1));
    assign_cnt = calloc(var_count > 0 ? var_count : 1, sizeof(unsigned));
    whale_vexpr = calloc(stack_size + WHALE_INLINE_EXTRA, sizeof(WhaleVExpr));
    whale_vmat = calloc(1, stack_size + WHALE_INLINE_EXTRA);
    whale_lmem = calloc(var_count > 0 ? var_count : 1, sizeof(WhaleLocal));
    loop_back = malloc((len + 1) * sizeof(*loop_back));
    whale_loop_trip = calloc(len + 1, sizeof(*whale_loop_trip));
    whale_loop_trip_g = malloc((len + 1) * sizeof(*whale_loop_trip_g));
    whale_loop_trip_exit = malloc((len + 1) * sizeof(*whale_loop_trip_exit));
    whale_loop_memset = calloc(len + 1, sizeof(*whale_loop_memset));
    whale_loop_countrec = calloc(len + 1, sizeof(*whale_loop_countrec));
    whale_loop_intreg = calloc(len + 1, sizeof(*whale_loop_intreg));
    whale_loop_reuse = calloc(len + 1, sizeof(*whale_loop_reuse));
    if (!targets || !seen || !snap || !cur || !args_used || !assign_cnt ||
        !whale_vexpr || !whale_vmat || !arg_obj_slot || !loc_slot ||
        !args_obj || !args_arr || !args_val || !args_written || !args_num ||
        !whale_lmem || !loop_back || !whale_loop_trip ||
        !whale_loop_trip_g || !whale_loop_trip_exit || !whale_loop_memset ||
        !whale_loop_countrec || !whale_loop_intreg || !whale_loop_reuse)
        { whale_out_line = __LINE__; goto out; }
    for (i = 0; i <= len; i++)
        loop_back[i] = -1;
    memset(whale_lo_c, 0, sizeof(whale_lo_c));
    memset(whale_lo_cv, 0, sizeof(whale_lo_cv));
    memset(whale_loc_obj, 0, sizeof(whale_loc_obj));
    for (i = 0; i < WHALE_STACK_SLOTS; i++) {
        whale_slot_local[i] = -1;
        whale_slot_local_off[i] = -1;
        whale_slot_local_len[i] = 0;
    }
    whale_mat_loc = -1;
    whale_mat_off = -1;
    whale_mat_len = 0;
    whale_obj_pending = 0;
    whale_undef_ret = 0;
    whale_ret_obj_g = 0;
    /* the file-level struct-layout state: one compilation owns it at a time.
       whale_vr_fn/vr_expect_slot are the previous compilation's speculative
       resolutions - a callee resolved for one function is meaningless for the
       next, and reusing its guard index would compile the wrong identity
       check into the new body. */
    whale_str_n = 0;
    whale_pool_next = 0;
    whale_col_overflow = 0;
    for (i = 0; i < WHALE_ATOM_MAX * 2; i++) {
        whale_col_struct[i] = -1;
        whale_col_bool[i] = 0;
        whale_str_vslot[i] = -1;
    }
    for (i = 0; i < WHALE_LAYOUT_SLOTS; i++) {
        whale_slot_base[i] = -1;
        whale_slot_n[i] = 0;
    }
    whale_str_fresh = -1;
    whale_str_fresh_n = 0;
    whale_str_obj_slot = -1;
    whale_inline_str_n = 0;
    whale_gen_has_wa = 0;
    whale_gen_has_field = 0;
    whale_gen_has_closure = 0;
    whale_sp_reset_all();
    for (i = 0; i < WHALE_VR_MAX; i++) {
        whale_vr_fn[i] = NULL;
        whale_vr_expect_slot[i] = -1;
    }

    /* pass 1: jump targets + which arguments are read */
    /* The previous opcode, for the one shallow test this pass makes about a return
       (see OP_return below). */
    prev_op = -1;
    for (pos = 0; pos < len; ) {
        int op = pc[pos];
        int sz = whale_op_size_of(op);

        if (sz <= 0 || pos + sz > len)
            { whale_out_line = __LINE__; goto out; }
        /* Any op that reaches the array cache group declares it. `get_length`
           reads _wsc.ai through the same cached pointer, and it used to be
           missing here - so a function that only measured an array's length
           (`return s + a.length`, no element access at all) emitted
           `_wsc.ai[0]` into a unit that never declared it, and TinyCC rejected
           the whole function ("field not found: ai"). It stayed hidden because
           such a function usually failed for another reason first. */
        if (op == OP_put_array_el || op == OP_get_array_el ||
            op == OP_get_length)
            whale_has_array = 1;
        if (op == OP_goto8 || op == OP_if_false8 || op == OP_if_true8) {
            int tgt = pos + 1 + (int8_t)pc[pos + 1];

            if (whale_dbg_env("WHALE_OP_DBG"))
                fprintf(stderr, "[tgt8] pos=%d op=%d tgt=%d\n", pos, op, tgt);
            if (tgt < 0 || tgt > len) {
                /* A jump outside the bytecode is not something the generator
                   can follow: its label would never be defined, and the emitted
                   `goto L<tgt>` would fail to parse. Refuse the function here,
                   where the reason is still visible, instead of letting the
                   parser report "label used but not defined" on a unit nobody
                   can trace back to an opcode. */
                if (getenv("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[tgt8] out of range: pos=%d op=%d tgt=%d len=%d\n",
                            pos, op, tgt, len);
                { whale_out_line = __LINE__; goto out; }
            }
            targets[tgt] = 1;
            if (tgt < pos)              /* backward jump: a loop back edge */
                loop_back[tgt] = pos;
        } else if (op == OP_goto16) {
            /* A 16-bit displacement, used once a function is long enough that an
               8-bit jump cannot reach. Missing this arm meant the target was never
               marked, so its label was never emitted and the generated unit failed
               to compile ("label 'L4' used but not defined") - which silently
               pushed a longer function back to the interpreter. */
            int tgt = pos + 1 + (int16_t)whale_get_u16(pc + pos + 1);

            if (whale_dbg_env("WHALE_OP_DBG"))
                fprintf(stderr, "[tgt16] pos=%d op=%d tgt=%d\n", pos, op, tgt);
            if (tgt >= 0 && tgt <= len) {
                targets[tgt] = 1;
                if (tgt < pos)
                    loop_back[tgt] = pos;
            }
        } else if (op == OP_goto || op == OP_if_false || op == OP_if_true) {
            int tgt = pos + 1 + (int32_t)whale_get_u32(pc + pos + 1);

            if (whale_dbg_env("WHALE_OP_DBG"))
                fprintf(stderr, "[tgt] pos=%d op=%d tgt=%d\n", pos, op, tgt);
            if (tgt < 0 || tgt > len) {
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[tgt] out of range: pos=%d op=%d tgt=%d len=%d\n",
                            pos, op, tgt, len);
                { whale_out_line = __LINE__; goto out; }
            }
            targets[tgt] = 1;
            if (tgt < pos)
                loop_back[tgt] = pos;
        } else if (op == OP_catch) {
            /* `catch L` is a jump target too: it is where the handler starts. Without
               this the label is never emitted and a `goto L` from a `throw` - or any
               later op that jumps into the catch block - has nowhere to land. */
            int ctgt = pos + 1 + (int32_t)whale_get_u32(pc + pos + 1);

            if (whale_dbg_env("WHALE_OP_DBG"))
                fprintf(stderr, "[catch-tgt] pos=%d raw=%u tgt=%d\n",
                        pos, (unsigned)whale_get_u32(pc + pos + 1), ctgt);
            targets[ctgt] = 1;
        } else if (op == OP_gosub) {
            /* `gosub L` is a jump target too, and the instruction after it is the
               return point the interpreter pushes as a JS int. The generator
               cannot carry that int - the value domain is doubles and parked
               slots - so each site gets an id and the matching `ret` dispatches
               on it. Both the target and the return point need labels. */
            int gtgt = pos + 1 + (int32_t)whale_get_u32(pc + pos + 1);
            int gret = pos + sz;

            if (whale_dbg_env("WHALE_OP_DBG"))
                fprintf(stderr, "[gosub-tgt] pos=%d tgt=%d ret=%d\n", pos, gtgt, gret);
            if (gtgt < 0 || gtgt > len || gret > len)
                { whale_out_line = __LINE__; goto out; }
            targets[gtgt] = 1;
            targets[gret] = 1;
            if (whale_gs_n < WHALE_GS_MAX) {
                whale_gs_pos[whale_gs_n] = pos;
                whale_gs_tgt[whale_gs_n] = gtgt;
                whale_gs_ret[whale_gs_n] = gret;
                whale_gs_n++;
            }
        } else if (op >= OP_get_arg0 && op < OP_get_arg0 + 4) {
            int ai = op - OP_get_arg0;

            args_used[ai] = 1;
            if (whale_next_is_field_read(pc, len, pos, sz))
                args_obj[ai] = 1;
            if (whale_feeds_array_use(pc, len, pos, sz))
                args_arr[ai] = 1;
            /* Stored into a field as its value (`{ type: type, props: props }`)
               and never used numerically: the tag is unknown (object, string,
               null), so it travels as an opaque value. A parameter used in any
               arithmetic keeps the double path. */
            if (whale_feeds_field_store(pc, len, pos, sz))
                args_val[ai] = 1;
            /* A parameter that is *called* - `function shape(name, fn) {
               fn(part); }` - has to travel as a JSValue, exactly like a global
               that is called: the numeric ABI has no room for a function, and
               `call1` on a NUM callee refuses the whole function. The global
               side has had this test for a while (whale_feeds_call_as_callee,
               used by the get_var arm); the argument side never did. */
            if (whale_feeds_call_as_callee(pc, len, pos, sz))
                args_val[ai] = 1;
            /* The four adjacency tests above look one instruction ahead, so they
               miss a store whose value is computed in between: `o.flag = a === b`
               is `get_arg0 o; get_arg1; get_arg2; strict_eq; put_field`, and the
               receiver is three instructions away from the store that uses it.
               `o` was therefore read as a double and put_field refused the whole
               function. The window walk follows the stack instead. */
            if (whale_feeds_object_use(pc, len, pos, sz))
                args_val[ai] = 1;
            if (whale_feeds_numeric(pc, len, pos, sz))
                args_num[ai] = 1;
        } else if (op == OP_get_arg) {
            int a = (int)whale_get_u16(pc + pos + 1);
            if (a >= 0 && a < arg_count) {
                args_used[a] = 1;
                if (whale_next_is_field_read(pc, len, pos, sz))
                    args_obj[a] = 1;
                if (whale_feeds_array_use(pc, len, pos, sz))
                    args_arr[a] = 1;
                if (whale_feeds_field_store(pc, len, pos, sz))
                    args_val[a] = 1;
                if (whale_feeds_call_as_callee(pc, len, pos, sz))
                    args_val[a] = 1;
                if (whale_feeds_object_use(pc, len, pos, sz))
                    args_val[a] = 1;
                if (whale_feeds_numeric(pc, len, pos, sz))
                    args_num[a] = 1;
            }
        } else if (op == OP_put_arg || op == OP_set_arg ||
                   (op >= OP_put_arg0 && op <= OP_set_arg3)) {
            /* A parameter assignment - `a = ...`, or the default-value
               initialisation the parser emits. The value lands in A<idx>, so
               the argument has to count as used: otherwise the prologue would
               not declare its local and the store would name a variable that
               does not exist.

               These were 429 of the 539 refusals in the Vite census - by far
               the largest single gap after special_object, and one no deeper
               work in the generator could reach, because the whole function
               was thrown away at the first store to a parameter. */
            int ai = (op == OP_put_arg || op == OP_set_arg)
                         ? (int)whale_get_u16(pc + pos + 1)
                         : (int)((op - OP_put_arg0) & 3);

            if (ai >= 0 && ai < arg_count) {
                args_used[ai] = 1;
                /* A stored parameter must be able to hold what is stored, and
                   `value = target[key]` / `d = f()` - the shapes that made this
                   arm 429 refusals in the Vite census - store something the
                   numeric path cannot name. The producer says which: a call, a
                   field read or an object parks the parameter; arithmetic and
                   literals leave it a double. */
                if (!whale_producer_numeric(prev_op))
                    args_written[ai] = 1;
            }
        } else if (op == OP_special_object) {
            /* `arguments` aliases the frame's argument slots - see
               whale_uses_arguments. */
            int sarg = (int)pc[pos + 1];

            if (sarg == 0 || sarg == 1)   /* ARGUMENTS, MAPPED_ARGUMENTS */
                whale_uses_arguments = 1;
        } else if (op == OP_fclosure || op == OP_fclosure8) {
            /* 'fclosure8 M' carries its pool index; the 5-byte 'fclosure'
               form follows a 'push_const M'. Either way this is a function
               declared in this body, and it lands in the local the next store
               writes - a compile-time fact, so a later call through that
               local can be expanded in place.

               A function *expression* assigned to a variable -
               `var g = function (v) { ... }` - has `set_name` between the
               closure and the store, because the name is taken from the
               assignment target. That is cosmetic, so the store is still the
               one this declaration lands in; skipping the set_name here is
               what lets `g(i)` expand inline instead of leaving `g` a parked
               value that turns the accumulator into a slot and refuses the
               whole function at the loop head. */
            int m = (op == OP_fclosure8)
                        ? (int)pc[pos + 1]
                        : ((pos >= 5 && pc[pos - 5] == OP_push_const)
                               ? (int)whale_get_u32(pc + pos - 5 + 1) : -1);
            int npos = pos + sz;
            int s4 = (npos < len) ? whale_op_size_of(pc[npos]) : 0;

            if (s4 > 0 && pc[npos] == OP_set_name)
                npos += s4;
            if (npos < len) {
                int s5 = whale_op_size_of(pc[npos]);
                int ln = (s5 > 0) ? whale_store_local(pc, len, npos, s5) : -1;

                if (m >= 0 && ln >= 0 && ln < var_count &&
                    whale_loc_fn_call_only(pc, len, ln))
                    whale_loc_fn[ln] = m;
            }
        } else if (op == OP_object) {
            /* the next store into a local names the one holding this object */
            whale_obj_pending = 1;
            /* Remember this literal's own define_field set: the OP_define_field
               instructions that belong to it, in definition order.

               The build is a straight line - `object, <value>, define_field,
               <value>, define_field, ...` - and its extent is simply the run of
               define_field instructions until the first op that is neither a
               value producer nor a define. `get_loc` counts as a value here
               because a literal's field can be another object this function
               already built (`p = { b: i, q: q }`). */
            if (whale_obj_atoms_cnt < WHALE_JIT_MAX_SLOTS) {
                int qpos = pos + sz;
                int na = 0;

                while (qpos < len) {
                    int qop = pc[qpos];
                    int qsz = whale_op_size_of(qop);

                    if (qsz <= 0 || qpos + qsz > len)
                        break;
                    if (qop == OP_define_field) {
                        if (na < WHALE_ATOM_MAX)
                            whale_obj_atoms[whale_obj_atoms_cnt][na++] =
                                (int)whale_get_u32(pc + qpos + 1);
                        qpos += qsz;
                        continue;
                    }
                    if (qop == OP_get_loc0 || qop == OP_get_loc1 ||
                        qop == OP_get_loc2 || qop == OP_get_loc3 ||
                        qop == OP_get_loc8 || qop == OP_get_loc ||
                        qop == OP_get_arg0 || qop == OP_get_arg1 ||
                        qop == OP_get_arg2 || qop == OP_get_arg3 ||
                        qop == OP_get_arg || qop == OP_push_0 ||
                        qop == OP_push_1 || qop == OP_push_2 ||
                        qop == OP_push_3 || qop == OP_push_4 ||
                        qop == OP_push_5 || qop == OP_push_6 ||
                        qop == OP_push_7 || qop == OP_push_i32 ||
                        qop == OP_push_const || qop == OP_push_minus1 ||
                        qop == OP_push_atom_value ||
                        qop == OP_get_field || qop == OP_get_field2 ||
                        qop == OP_add || qop == OP_sub || qop == OP_mul ||
                        qop == OP_mod) {
                        qpos += qsz;     /* a value for the next define_field */
                        continue;
                    }
                    break;               /* the literal's build has ended */
                }
                if (na > 0) {
                    /* Also fold in the fields this same local gains later:
                       `var o = {p,q}; o.r = 0;` adds `r` to o's shape after the
                       literal. The column has to exist for that store, so it
                       belongs in o's layout even though the literal never
                       mentions it. A field added to a DIFFERENT local must not
                       leak in, so the scan follows only the local this literal
                       is stored into - which is the store immediately after the
                       literal's last define_field.

                       That store can be `set_loc` as well as `put_loc`: inside
                       a block (or when the value stays live) the parser emits
                       set_loc, and reading only the put_* forms missed the
                       local entirely - `var o = {p,q}; o.r = 0;` then had no
                       column for `r` and the whole function fell back. */
                    int dst = -1;

                    if (qpos < len) {
                        int dop = pc[qpos];

                        if (dop >= OP_put_loc0 && dop <= OP_put_loc3)
                            dst = dop - OP_put_loc0;
                        else if (dop >= OP_set_loc0 && dop <= OP_set_loc3)
                            dst = dop - OP_set_loc0;
                        else if (dop == OP_put_loc8 || dop == OP_set_loc8)
                            dst = (int)pc[qpos + 1];
                        else if (dop == OP_put_loc || dop == OP_set_loc)
                            dst = (int)whale_get_u16(pc + qpos + 1);
                    }

                    if (dst >= 0 && dst < var_count) {
                        int rpos = qpos + whale_op_size_of(pc[qpos]);

                        while (rpos < len) {
                            int rop = pc[rpos];
                            int rsz = whale_op_size_of(rop);
                            int ra, k;

                            if (rsz <= 0 || rpos + rsz > len)
                                break;
                            /* `get_loc d; <value>; put_field atom` - the field
                               the local gains after its literal. */
                            if (rop == OP_put_field) {
                                int atom = (int)whale_get_u32(pc + rpos + 1);

                                for (k = 0; k < na; k++)
                                    if (whale_obj_atoms[whale_obj_atoms_cnt][k] == atom)
                                        break;
                                if (k == na && na < WHALE_ATOM_MAX)
                                    whale_obj_atoms[whale_obj_atoms_cnt][na++] = atom;
                                rpos += rsz;
                                continue;
                            }
                            ra = whale_writes_local(rop, pc, rpos);
                            if (ra == dst)
                                break;   /* the local is overwritten: stop */
                            rpos += rsz;
                        }
                    }
                    if (whale_dbg_env("WHALE_JIT_DUMP")) {
                        int z;
                        fprintf(stderr, "[lit] pos=%d n=%d ids=[", pos, na);
                        for (z = 0; z < na; z++)
                            fprintf(stderr, "%s%d", z ? "," : "",
                                    whale_obj_atoms[whale_obj_atoms_cnt][z]);
                        fprintf(stderr, "]\n");
                    }
                    whale_obj_pos[whale_obj_atoms_cnt] = pos;
                    whale_obj_end[whale_obj_atoms_cnt] = qpos;
                    whale_obj_atoms_n[whale_obj_atoms_cnt] = na;
                    whale_obj_atoms_cnt++;
                }
            }
        } else if (op == OP_inc_loc || op == OP_dec_loc || op == OP_add_loc) {
            {   /* these write a local too, so it is not a constant.
                   Weighted higher than one put_loc: a loop counter is written
                   once per iteration. */
                int a = (int)pc[pos + 1];
                if (a < var_count) {
                    assign_cnt[a] += 4;
                }
            }
        } else if (op >= OP_put_loc0 && op <= OP_put_loc3) {
            int a = op - OP_put_loc0;

            assign_cnt[a]++;
            if (whale_obj_pending && a < var_count) {
                whale_loc_obj[a] = 1;
                whale_obj_pending = 0;
            }
        } else if (op == OP_put_loc8) {
            if ((int)pc[pos + 1] < var_count) {
                assign_cnt[pc[pos + 1]]++;
                if (whale_obj_pending) {
                    whale_loc_obj[pc[pos + 1]] = 1;
                    whale_obj_pending = 0;
                }
            }
        } else if (op == OP_put_loc) {
            int a = (int)whale_get_u16(pc + pos + 1);

            if (a < var_count) {
                assign_cnt[a]++;
                if (whale_obj_pending) {
                    whale_loc_obj[a] = 1;
                    whale_obj_pending = 0;
                }
            }
        } else if (op == OP_put_loc_check || op == OP_put_loc_check_init) {
            /* The TDZ-checked store. Missing it here is the `let`-counter
               version of the set_loc hole below: `for (let i = 0; ...; i++)`
               writes its counter with put_loc_check, so the counter was counted
               as single-assignment and the constant propagator folded the loop
               head to the literal 0 - the loop then never exited (measured: an
               infinite loop, not a wrong number). */
            int a = (int)whale_get_u16(pc + pos + 1);

            if (a < var_count) {
                assign_cnt[a]++;
                if (whale_obj_pending) {
                    whale_loc_obj[a] = 1;
                    whale_obj_pending = 0;
                }
            }
        } else if (op == OP_set_loc_uninitialized) {
            /* The TDZ marker is a store too, and it must not leave the local
               looking unwritten: a declaration alone would then read as a
               constant nothing ever set. */
            int a = (int)whale_get_u16(pc + pos + 1);

            if (a < var_count)
                assign_cnt[a]++;
        } else if ((op >= OP_set_loc0 && op <= OP_set_loc3) ||
                   op == OP_set_loc8 || op == OP_set_loc) {
            /* set_loc stores too (and leaves the value): missing it here
               miscounts a loop-carried variable as single-assignment, and the
               constant propagator then rewrites the loop body with the initial
               value - a silent wrong answer, the same class as the inc_loc
               hole fixed in <13>. */
            int a = (op == OP_set_loc8) ? (int)pc[pos + 1]
                : (op == OP_set_loc) ? (int)whale_get_u16(pc + pos + 1)
                : op - OP_set_loc0;

            if (a < var_count) {
                assign_cnt[a]++;
                /* set_loc stores an object just as put_loc does, and the
                   "does this function return an object" test reads this array.
                   `var o = {...}; return o` compiles to set_loc + get_loc, so
                   missing it here let the frame-column layout be chosen for a
                   function whose object escapes - the return then found a
                   struct type in a slot that never held a real object, and
                   every field read back undefined. */
                if (whale_obj_pending) {
                    whale_loc_obj[a] = 1;
                    whale_obj_pending = 0;
                }
            }
        } else if (op == OP_get_field || op == OP_get_field2 || op == OP_put_field) {
            /* the offset the profile table is keyed by: the access site's operand,
               which is the opcode offset plus one */
            if (whale_field_sites_n < WHALE_ATOM_MAX)
                whale_field_sites[whale_field_sites_n++] = pos + 1;
        } else if (op == OP_define_field) {
            int atom = (int)whale_get_u32(pc + pos + 1);

            if (whale_def_atoms_n < WHALE_ATOM_MAX)
                whale_def_atoms[whale_def_atoms_n++] = atom;
        } else if (op == OP_put_field) {
            int atom = (int)whale_get_u32(pc + pos + 1);

            if (whale_put_atoms_n < WHALE_ATOM_MAX)
                whale_put_atoms[whale_put_atoms_n++] = atom;
        } else if (op == OP_return) {
            /* Does this function hand an object back? If so, the objects it builds have
               to be real ones - they leave, and another compilation will meet them. A
               function that returns a number keeps the frame-column path, which needs
               no allocation and is already fast.

               The test is deliberately shallow: the opcode just before the return, and
               whether that local is known to hold an object. That is the shape a factory
               has, and it is all this pass can see. */
            if ((prev_op >= OP_get_loc0 && prev_op <= OP_get_loc3 &&
                 whale_loc_obj[prev_op - OP_get_loc0]) ||
                prev_op == OP_define_field || prev_op == OP_object)
                whale_ret_obj_g = 1;
        } else if (op == OP_put_array_el) {
            /* A local object stored into an array leaves the function's own
               lifetime, so a frame-column layout gets materialised into a
               real object on every store (ObjNew + one ObjDefineNum per
               column). Marking the function as one that hands objects over
               would make the literal build a real struct directly - and that
               was tried: StructNew per iteration (one JSObject plus a block
               allocation, plus the GC scan each allocation triggers) measured
               612ms against 430 for the materialising path. The wall is
               JS_NewObjectClass itself, not the column layout, so the mark
               stays off until the allocator has a lighter path for this
               class. */        } else if (op == OP_call || (op >= OP_call0 && op <= OP_call3) ||
                   op == OP_call_constructor) {
            whale_has_call = 1;
            /* Where this call is, for the "nothing after this point may call"
               gate the layout arms test. That gate reads whale_call_pos[last] and
               was written against an array nothing ever filled - whale_call_n
               stayed 0, so `whale_call_n == 0` short-circuited every time and the
               protection never ran. A local that is laid out and then reassigned
               from a call is what it exists to prevent: `st` in immutable_update
               was laid out at pos 0 with setField() called at pos 44, and the
               columns went stale on the first iteration. */
            if (whale_call_n < WHALE_CALL_MAX)
                whale_call_pos[whale_call_n++] = pos;
        } else if (op >= OP_get_var_ref0 && op < OP_get_var_ref0 + 4) {
            /* Only a slot used as a call target has to be this very function;
               in the other reading the same slot is read as a value, which the
               prologue parks once. A slot read as an array or a method receiver
               is such a value too - the numeric domain cannot hold it - so it
               needs the parked slot as much as a call target does. */
            {
                int a0 = op - OP_get_var_ref0;
                int trusted_self = 0;

                if (whale_var_ref_feeds_call(pc, len, pos, sz)) {
                    if (whale_assume_self) {
                        var_ref_used[a0] = 1;
                        whale_gen_self_ref = 1;
                        trusted_self = 1;
                    } else {
                        var_ref_val[a0] = 1;
                    }
                } else if (whale_feeds_array_use(pc, len, pos, sz) ||
                           whale_feeds_method_call(pc, len, pos + sz) ||
                           whale_next_is_field_read(pc, len, pos, sz) ||
                           whale_feeds_field_store(pc, len, pos, sz) ||
                           /* The four tests above look one instruction ahead, so
                              they miss a store whose value is computed in
                              between: `holder.m = a` is get_var_ref holder;
                              get_arg0; put_field. The window walk follows the
                              stack instead. */
                           whale_consumes_value_at(pc, len, pos + sz) == 1) {
                    var_ref_val[a0] = 1;
                }
                /* The recursive self-reference is the one closure shape the
                   direct emitter is trusted for - it is what fib is. Anything
                   else in a cell (a captured value, a captured helper) is what
                   made jit-fclosure-return.js and closure_two fail under it. */
                if (!trusted_self)
                    whale_gen_has_closure = 1;
            }
            /* Every value read or write gets the slot a pval: get_var_ref and
               put_var_ref become tag-checked loads and stores through the
               cell pointer, zero helper calls per access. */
            var_ref_rw[op - OP_get_var_ref0] = 1;
        } else if (op == OP_get_var_ref || op == OP_get_var_ref_check) {
            /* OP_get_var_ref_check is the same read with a TDZ test in front.
               Missing it here is not a missed optimisation: the generator emits
               the tag-checked load through `_p<idx>`, the prologue only fetches
               a cell for the slots this scan marked, and so the load read an
               uninitialised pointer. It never showed up before because the
               opcode had no arm and every function containing it bailed at
               compile time - the arm is what made an existing hole reachable. */
            int a = (int)whale_get_u16(pc + pos + 1);

            if (a >= 0 && a < WHALE_VR_MAX) {
                if (whale_var_ref_feeds_call(pc, len, pos, sz)) {
                    if (whale_assume_self) {
                        var_ref_used[a] = 1;
                        whale_gen_self_ref = 1;
                    } else {
                        var_ref_val[a] = 1;
                        whale_gen_has_closure = 1;
                    }
                } else if (whale_feeds_array_use(pc, len, pos, sz) ||
                           whale_feeds_method_call(pc, len, pos + sz) ||
                           whale_next_is_field_read(pc, len, pos, sz) ||
                           whale_feeds_field_store(pc, len, pos, sz) ||
                           whale_consumes_value_at(pc, len, pos + sz) == 1) {
                    /* Same as the short form above: a slot read as a container
                       is a value, not a number. */
                    var_ref_val[a] = 1;
                    whale_gen_has_closure = 1;
                } else {
                    whale_gen_has_closure = 1;
                }
                var_ref_rw[a] = 1;
            }
        } else if (op == OP_put_var_ref || (op >= OP_put_var_ref0 && op <= OP_put_var_ref3) ||
                   op == OP_put_var_ref_check || op == OP_put_var_ref_check_init) {
            int w = (op == OP_put_var_ref || op == OP_put_var_ref_check ||
                     op == OP_put_var_ref_check_init)
                        ? (int)whale_get_u16(pc + pos + 1)
                        : op - OP_put_var_ref0;

            if (w >= 0 && w < WHALE_VR_MAX)
                var_ref_rw[w] = 1;
            if (w >= 0 && w < WHALE_VR_MAX)
                var_ref_written[w] = 1;
            whale_gen_has_closure = 1;
        } else if (op == OP_set_var_ref || (op >= OP_set_var_ref0 && op <= OP_set_var_ref3)) {
            int w = (op == OP_set_var_ref) ? (int)whale_get_u16(pc + pos + 1)
                                           : op - OP_set_var_ref0;

            whale_gen_has_closure = 1;
            if (w >= 0 && w < WHALE_VR_MAX) {
                var_ref_rw[w] = 1;
                var_ref_written[w] = 1;
            }
        }
        prev_op = op;
        pos += sz;
    }

    /* A store to a name no literal defined would add a property, which changes
       the shape and invalidates every cached value pointer. Claim the shape is
       fixed only when that cannot happen, and only in a function with no calls -
       an object that cannot be passed anywhere cannot be reshaped from outside
       either. */
    /* An object's field pointers stay valid as long as nothing adds or removes a
       property. A call could hand the object to something that does, so a call
       is only acceptable outside every loop: the common front-end shape is a
       factory called once before the loop (`var o = make(); for (...) ...`), and
       refusing that sent objfields to the interpreter at 26x. */
    whale_shape_stable = whale_generic_mode ? 0 : 1;
    /* ELS: a pinned local whose live range crosses a call pays spill+reload
       per call and risks stale reloads (its slot is only written by the
       call writeback). If any loop body contains a call - a bytecode call or
       any opcode the generator may lower to a helper call - local pinning is
       off for the whole function: the net is zero or negative. _wv pins are
       unaffected (fold temporaries never span a call). */
    whale_loop_has_call = 0;
    whale_loop_shape_dirty = 0;
    whale_loop_has_bcall = 0;
    whale_reuse_n = 0;
    memset(whale_reuse_map, 0xff, sizeof(whale_reuse_map));
    {
        int k;

        for (k = 0; k < whale_call_n; k++) {
            int tgt;

            for (tgt = 0; tgt < len; tgt++) {
                if (loop_back[tgt] >= 0 && whale_call_pos[k] >= tgt &&
                    whale_call_pos[k] <= loop_back[tgt]) {
                    whale_shape_stable = 0;
                    whale_loop_has_call = 1;
                    whale_loop_has_bcall = 1;
                    break;
                }
            }
        }
    }
    {
        int k;

        for (k = 0; k < whale_put_atoms_n && whale_shape_stable; k++) {
            int j, found = 0;

            for (j = 0; j < whale_def_atoms_n; j++)
                if (whale_def_atoms[j] == whale_put_atoms[k])
                    found = 1;
            if (!found)
                whale_shape_stable = 0;
        }
    }
    /* Loop-level stability table: for each head, 1 when the body is stable
       even if the function is not. The body must hold no call and add no
       property: every put inside hits the define set plus puts that ran
       before the head (a pre-loop store grows the shape once, early - the
       loop itself then sees a fixed shape). Only single-loop functions take
       it (multi-loop sharing of the predef set is not worth the bookkeeping;
       they keep the function level). */
    whale_loop_stable = calloc(len + 1, 1);
    if (whale_loop_stable && info->loop_count == 1) {
        int h;

        for (h = 0; h <= len; h++) {
            int back, q, qsz, ok;

            if (loop_back[h] < 0)
                continue;
            back = loop_back[h];
            /* pre-loop puts: put_field atoms before the head. */
            whale_loop_predef_n = 0;
            for (q = 0; q < h; ) {
                int qo = (int)pc[q];

                qsz = whale_op_size_of(qo);
                if (qsz <= 0 || q + qsz > h)
                    break;
                if (qo == OP_put_field && qsz >= 5) {
                    int atom = (int)whale_get_u32(pc + q + 1);

                    if (whale_loop_predef_n < WHALE_ATOM_MAX)
                        whale_loop_predef[whale_loop_predef_n++] = atom;
                }
                q += qsz;
            }
            ok = 1;
            for (q = h; q <= back && ok; ) {
                int qo = (int)pc[q];

                qsz = whale_op_size_of(qo);
                if (qsz <= 0 || q + qsz > len)
                    break;
                if (qo == OP_put_field && qsz >= 5) {
                    int atom = (int)whale_get_u32(pc + q + 1);
                    int j, found = 0;

                    for (j = 0; j < whale_def_atoms_n && !found; j++)
                        if (whale_def_atoms[j] == atom)
                            found = 1;
                    for (j = 0; j < whale_loop_predef_n && !found; j++)
                        if (whale_loop_predef[j] == atom)
                            found = 1;
                    if (!found)
                        ok = 0;
                }
                q += qsz;
            }
            if (ok) {
                int k, incall = 0;

                for (k = 0; k < whale_call_n; k++)
                    if (whale_call_pos[k] >= h && whale_call_pos[k] <= back)
                        incall = 1;
                if (!incall)
                    whale_loop_stable[h] = 1;
            }
        }
    }
    whale_loop_stable_tab = whale_loop_stable;

    /* A parameter that is stored into a field and never used numerically is
       opaque: it cannot be unboxed as a double, but the body never needs its
       double either. `props` in createElement is exactly that, and the old
       classification sent every call through the numeric entry guard - flag=1,
       every time, so the factory never ran compiled code (vnode entries=1).

       A *stored* parameter keeps the parked decision even when it is read as a
       number too: the store is what has to be accommodated, and a numeric read
       of a parked value still works (the value is unboxed where it is used).
       `x = x + 1` keeps the double - its producer is arithmetic. */
    for (i = 0; i < arg_count; i++) {
        if (args_num[i] && !args_written[i])
            args_val[i] = 0;
        if (args_written[i])
            args_val[i] = 1;
        /* The conservative version makes no assumption about argument types:
           every parameter travels as a JSValue in an object slot, so the entry
           guard accepts anything and the body reads it through the generic
           helpers. That is what lets an entry-guard refusal (deopt 4) re-run
           the call on this version instead of dropping to the interpreter. */
        if (whale_generic_mode && args_used[i])
            args_val[i] = 1;
    }
    whale_arg_objs = args_obj;
    whale_arg_arrs = args_arr;
    whale_arg_vals = args_val;

    /* A function with both `return;` and `return <value>` - the
       `function (err) { if (err) return; work(); }` callback shape. The emit
       pass has to know before it reaches the FIRST return arm whether the
       function mixes shapes, because that arm decides how every result travels
       (see OP_return/OP_return_undef). One extra linear scan; the bytecode walk
       is already three of them. */
    {
        int n_undef = 0, n_value = 0;

        for (pos = 0; pos < len; ) {
            int op = pc[pos];
            int sz = whale_op_size_of(op);

            if (sz <= 0 || pos + sz > len)
                break;
            if (op == OP_return_undef)
                n_undef++;
            else if (op == OP_return)
                n_value++;
            pos += sz;
        }
        ret_mixed = (n_undef > 0 && n_value > 0);
    }

    /* pass 2: emit tokens. Nothing here builds text - the generator pushes
       tokens into TinyCC's parser directly, so there is no lexer and no
       keyword table, and keywords are compile-time constants. */

    /* Which locals each loop body writes, for loop-invariance below. Built
       from the pass-1 back-edge table: one scan of [head, back] per loop.
       Freed with the rest at out:. The same scan counts reads+writes per
       local inside loop bodies (whale_loop_heat): the ELS decision below pins
       the hottest numeric locals. */
    whale_loop_written = NULL;
    whale_loop_wn = 0;
    /* Set unconditionally: it gates the _wv pin pool, and a function with no
       locals (a top-level script - everything lives in var_refs) skipped the
       block below and inherited the previous function's count. A script with
       two loops then took the pin branch and named `_wv0` in a prologue that
       had not declared it - `'_wv0' undeclared`, and the whole unit was
       dropped. */
    whale_emit_loop_count = info->loop_count;
    if (var_count > 0) {
        int h;

        whale_loop_written = calloc((size_t)(len + 1) * var_count, 1);
        if (!whale_loop_written)
            { whale_out_line = __LINE__; goto out; }
        whale_loop_wn = var_count;
        memset(whale_loop_heat, 0, sizeof(whale_loop_heat));
        for (h = 0; h <= len; h++) {
            if (loop_back[h] >= 0) {
                int q = h, qsz;

                while (q <= loop_back[h]) {
                    int qo = (int)pc[q];
                    int w, r = -1;

                    qsz = whale_op_size_of(qo);
                    if (qsz <= 0 || q + qsz > len)
                        break;
                    /* any opcode that may lower to a helper call disqualifies
                       local pinning for the whole function (see
                       whale_loop_has_call above). TRIED: exempting field
                       access under a proven-stable shape (helpers run once,
                       never touch pin homes) - writeOrder gained 3ms but
                       objshape lost 17ms (pin pool pressure against long
                       conversion chains). Reverted: pinning stays numeric-only.
                       Object loops keep their field caches (two-state/poly),
                       which is where their wins come from. */
                    if (!whale_is_pure_num_op(qo))
                        whale_loop_has_call = 1;
                    w = whale_writes_local(qo, pc, q);
                    if (w >= 0 && w < var_count) {
                        whale_loop_written[(size_t)h * var_count + w] |=
                            (qo == OP_inc_loc || qo == OP_dec_loc)
                            ? WHALE_WRITE_COUNTER : WHALE_WRITE_VALUE;
                        if (w < WHALE_JIT_MAX_SLOTS)
                            whale_loop_heat[w] += 2;
                        /* A store into an object-holding local inside a loop
                           may land a second identity in the same slot (e.g.
                           `a = other`), reshaping it: VAL-slot field caches
                           are not stable then. put_field (field-value stores)
                           does not come through here as a local write of the
                           object itself - writes_local names the value local
                           for put_loc/set_loc/add/inc/dec, and -1 for field
                           stores - so plain value traffic is unaffected. */
                        if (w < WHALE_JIT_MAX_SLOTS && whale_loc_obj[w])
                            whale_loop_shape_dirty = 1;
                    }
                    /* A fresh object created inside a loop may be stored over
                       a cached slot on some trip: same verdict. */
                    if (qo == OP_object)
                        whale_loop_shape_dirty = 1;
                    /* reads: get_loc family (get_loc0_loc1 reads two) */
                    if (qo >= OP_get_loc0 && qo <= OP_get_loc3)
                        r = qo - OP_get_loc0;
                    else if (qo == OP_get_loc8)
                        r = (int)pc[q + 1];
                    else if (qo == OP_get_loc)
                        r = (int)whale_get_u16(pc + q + 1);
                    else if (qo == OP_get_loc0_loc1) {
                        if (0 < var_count && 0 < WHALE_JIT_MAX_SLOTS)
                            whale_loop_heat[0]++;
                        r = 1;
                    }
                    if (r >= 0 && r < var_count && r < WHALE_JIT_MAX_SLOTS)
                        whale_loop_heat[r]++;
                    q += qsz;
                }
            }
        }
    }

    /* Small-trip-count loop unrolling table, indexed by loop head position.
       whale_loop_trip[h] > 0 means the loop at h runs exactly that many times
       and loop_end() expands its body inline instead of emitting the loop.
       Only the narrow shape is recognised: `g = 0` right before the head,
       `g < K` (K a small integer literal, K <= 8) as the head test, `g++` at
       the back edge, no other write to g inside, no call inside, and no jump
       that leaves the body except through the head test's exit. Anything else
       leaves 0 and the loop is emitted as before. */
    {
        int h;

        /* NB: these are heap arrays (len+1 ints), not statics - sizeof the
           pointer would only clear 8 bytes. */
        memset(whale_loop_trip, 0, ((size_t)len + 1) * sizeof(*whale_loop_trip));
        memset(whale_loop_trip_g, 0xff, ((size_t)len + 1) * sizeof(*whale_loop_trip_g));
        memset(whale_loop_trip_exit, 0xff, ((size_t)len + 1) * sizeof(*whale_loop_trip_exit));
        memset(whale_loop_memset, 0, ((size_t)len + 1) * sizeof(*whale_loop_memset));
        memset(whale_loop_countrec, 0, ((size_t)len + 1) * sizeof(*whale_loop_countrec));
        for (h = 0; h <= len; h++) {
            if (loop_back[h] >= 0) {
                int trip = 0, g = -1, exitp = -1;

                trip = whale_loop_trip_of(pc, len, h, loop_back[h], var_count,
                                          loop_back, targets,
                                          whale_call_pos, whale_call_n,
                                          &g, &exitp);
                if (trip > 0 && h <= len) {
                    whale_loop_trip[h] = trip;
                    whale_loop_trip_g[h] = g;
                    whale_loop_trip_exit[h] = exitp;
                }
                {
                    WhaleMemsetLoop ms;

                    memset(&ms, 0, sizeof(ms));
                    if (whale_loop_memset_of(pc, len, h, loop_back[h],
                                             var_count, loop_back,
                                             whale_call_pos, whale_call_n,
                                             &ms) &&
                        h <= len)
                        whale_loop_memset[h] = ms;
                }
                {
                    WhaleCountLoop cs;

                    memset(&cs, 0, sizeof(cs));
                    cs.g = -1;
                    cs.acc = -1;
                    cs.exitp = -1;
                    if (whale_loop_count_of(pc, len, h, loop_back[h],
                                            var_count, loop_back,
                                            whale_call_pos, whale_call_n,
                                            &cs) &&
                        h <= len)
                        whale_loop_countrec[h] = cs;
                }
                {
                    WhaleIntLoop ir;

                    memset(&ir, 0, sizeof(ir));
                    ir.g = -1;
                    ir.exitp = -1;
                    if (whale_loop_int_of(pc, len, h, loop_back[h],
                                            var_count, loop_back,
                                            whale_call_pos, whale_call_n,
                                            &ir) &&
                        h <= len)
                        whale_loop_intreg[h] = ir;
                }
                {
                    WhaleReuseLoop ru;
                    int objpos = -1, arrpos = -1;

                    memset(&ru, 0, sizeof(ru));
                    if (whale_loop_reuse_of(pc, len, h, loop_back[h],
                                            var_count, loop_back,
                                            whale_call_pos, whale_call_n,
                                            &objpos, &arrpos) &&
                        h <= len &&
                        whale_loop_reuse_writeonly(pc, len, h, loop_back[h],
                                                   var_count, objpos, arrpos,
                                                   arg_count, args_obj,
                                                   args_arr, whale_loc_obj)) {
                        ru.ok = 1;
                        ru.objpos = objpos;
                        ru.arrpos = arrpos;
                        whale_loop_reuse[h] = ru;
                    }
                }
            }
        }
        /* Int-region summary: enabled only with exactly one recognised loop
           (mirrors are per-function globals; two regions could name the same
           local). The emit pass consults whale_int_mirror/depth, the exit
           edge consults whale_int_exit, the entry guard whale_int_need_guard.
           Zeroed every compilation - a stale mirror is a wrong answer.

           The exit boxing lives in the label arm below, AFTER the label -
           it used to be emitted before it, between the back edge's `goto`
           and the `L<exit>:` definition, where no edge could reach it. Every
           loop that read its own counter afterwards answered 0 (note <145>). */
        memset(whale_int_mirror, 0, sizeof(whale_int_mirror));
        whale_int_ok = 0;
        whale_int_in = 0;
        whale_int_head = -1;
        whale_int_exit = -1;
        whale_int_g = -1;
        whale_int_need_guard = 0;
        whale_int_worth = 0;
        whale_int_k_arg = -1;
        if (1) {
            int nh = 0, fh = -1, hh;

            for (hh = 0; hh <= len; hh++)
                if (whale_loop_intreg[hh].ok) {
                    nh++;
                    fh = hh;
                }
            if (nh == 1 && fh >= 0 && !whale_generic_mode) {
                int d;

                for (d = 0; d < var_count && d < WHALE_JIT_MAX_SLOTS; d++)
                    whale_int_mirror[d] = whale_loop_intreg[fh].mirror[d];
                whale_int_ok = 1;
                whale_int_head = fh;
                whale_int_exit = whale_loop_intreg[fh].exitp;
                whale_int_g = whale_loop_intreg[fh].g;
                whale_int_need_guard = whale_loop_intreg[fh].need_guard;
                whale_int_k_arg = whale_loop_intreg[fh].k_arg;
                /* Does the mirror buy anything the emitter cannot do without?
                   The induction variable `g` is mirrored in every recognised
                   loop, and its mirror is worth nothing on its own: the
                   emitter's own loop lowering already keeps `g` in a register.
                   What the mirror is FOR is a second local - an accumulator
                   that bitwise ops read and write (`acc` in bitops). A loop
                   with only `g` mirrored is a plain numeric loop, and wwx64
                   runs those faster than TCC (measured: arith 65 vs 93,
                   branch 28 vs 81, locals 26 vs 94, mixed 55 vs 180).

                   So the takeover is refused only when there is a mirrored
                   local other than `g` - that is the case the emitter cannot
                   honour and the one the mirror was written for. */
                {
                    int q, nm = 0;

                    for (q = 0; q < var_count && q < WHALE_JIT_MAX_SLOTS; q++)
                        if (whale_int_mirror[q] && q != whale_int_g)
                            nm++;
                    whale_int_worth = nm > 0;
                }
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[intreg] ok=1 g=%d worth=%d\n",
                            whale_int_g, whale_int_worth);
            }
        }
    }

    /* The direct emitter gets first refusal on the numeric core, but only now:
       the int-region decision above is the generator's, and the emitter cannot
       honour it. wwx64_walk reads the bytecode itself and builds its own types,
       so a `I<idx>` mirror the generator decided on is invisible to it - it
       keeps the accumulator in an xmm pool register as a double. Measured on
       `bitops`: the TCC path, which honours the mirror, is 70ms against 123ms.

       So the rule is the one every other type decision follows: the generator
       decides, the backend executes. When it decided on an int mirror, the
       function goes to the backend that can run it.

       This has to sit after the loop analysis and before the preamble: the
       takeover truncates the token sink at core_out_save, and the preamble has
       to be committed first either way. */
#ifdef TCC_TARGET_X86_64
    if (whale_wwx64_enabled() && !info->prefer_gcc
        && !whale_generic_mode && !whale_int_worth
        && !whale_gen_has_closure
        && whale_wwx64_try(info, &whale_core_native)) {
        whale_core_is_native = 1;
        whale_core_native_id = whale_wwx64_last_id();
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "[wwx64] core #%d taken over, wrapper stays TinyCC\n",
                    whale_core_native_id);
    } else if (whale_dbg_env("WHALE_JIT_DUMP")) {
        fprintf(stderr, "[wwx64] declined: enabled=%d closure=%d intworth=%d selfref=%d\n",
                whale_wwx64_enabled(), whale_gen_has_closure, whale_int_worth,
                whale_gen_self_ref);
    }

#endif
    /* preamble: types only. JSValue must match quickjs.h exactly, because it is
       passed *by value* across the JIT/host boundary (function arguments and
       return values). quickjs.h uses the {union, int64_t tag} form on 64-bit,
       i.e. 16 bytes - NOT the 8-byte NAN-boxed uint64_t. Getting this wrong
       makes every JSValue argument/return garbage on the host side.

       From here the encoders write into the folding workspace; the preamble and
       the declarations below are structural, so they are committed as one
       block before the bytecode loop starts. */
    fold_begin();
    wk(JS_WK_TYPEDEF); wk(JS_WK_UNION); wt('{');
        wk(JS_WK_INT); wt_id("int32"); wt(';');
        wk(JS_WK_DOUBLE); wt_id("float64"); wt(';');
        wk(JS_WK_VOID); wt('*'); wt_id("ptr"); wt(';');
    wt('}'); wt_id("JSValueUnion"); wt(';');
    wk(JS_WK_TYPEDEF); wk(JS_WK_STRUCT); wt('{');
        wt_id("JSValueUnion"); wt_id("u"); wt(';');
        wk(JS_WK_LONG); wk(JS_WK_LONG); wt_id("tag"); wt(';');
    wt('}'); wt_id("JSValue"); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleDeoptNote"); wt('(');
    wt_id("void"); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("flag"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleDeoptWhy"); wt('(');
    wt_id("void"); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("code"); wt(')'); wt(';');
    /* Only declared when it will be called. This diagnostic earned its keep -
       it is what proved the compiled core itself returned the wrong value
       rather than the boxing wrapper - but a symbol the generated code never
       references is a token per unit and a lookup per compile. */
    if (getenv("WHALE_CORE_RET")) {
        wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleCoreRet"); wt('(');
        wt_id("void"); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("tag"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    }
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefGetNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(','); wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefCheck"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleTypeofKind"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("kind"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleTypeofValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("val_slot"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleSpecialObject"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("sarg"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArgSetNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArgSetVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wk(JS_WK_INT); wt_id("val_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhalePushThis"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCheckCtor"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCmpValNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_INT); wt_id("b_slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSlotIsNil"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("mode"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefGetObj"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    /* Runtime identity guard for a speculatively inlined closure-slot call
       target: does the slot still hold the function the call site was
       compiled against? The expected function travels as a table index
       (JS_WhaleVrExpectAdd, a compile-time call), never as a pointer
       literal - the token emitters have no 64-bit literal. */
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt('*'); wt_id("JS_WhaleVarRefPval"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefIsFn"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("expect_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefSetNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(','); wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefSetVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        wk(JS_WK_INT); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleVarRefIsSelf"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_VOID); wt('*'); wt('*');
        wt_id("var_refs"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wt_id("JSValue"); wt_id("self"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("whale_jit_box_num"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_DOUBLE); wt_id("d"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCheckStack"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("whale_jit_unbox_num"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt_id("v"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("dst"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleNewFloat64"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_DOUBLE); wt_id("d"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleNewBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("b"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleUndefined"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(')'); wt(';');
    /* typed-array helpers (WHALE_T_OBJ). Declared like everything else: with no
       prototype TinyCC applies the C89 implicit declaration, a `double` argument
       then goes to the wrong register, and every call silently turns into a
       deopt. */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleGetGlobalObj"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleNewU8Array"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("ctor_slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("n"); wt(','); wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleTAU8Get"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleTAU8Set"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt_id("JS_WhaleTAU8Ptr"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("len_out"); wt(')'); wt(';');
    /* Plain-object fields. Every one of these needs a prototype here as well as
       a tcc_add_symbol: without it TinyCC falls back to an implicit declaration
       and the call passes the arguments wrong, which looks like the code simply
       not working. */
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleObjSlotNull"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleObjSlotUndef"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    /* Move a pending exception into the handler's slot. The generated code uses
       JS_WhaleObjSlot (already declared below) plus these two, so a `catch` can
       be entered from a CALL's throw and not only from an OP_throw. */
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleTakeException"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleObjSlotEmptyString"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSlotAtom"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjDefineValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("val_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjDefineNull"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjDefineAtom"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("val_atom"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjStoreValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("val_slot"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("shape_cache"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("ptr_cache"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCpoolSlot"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCpoolClosure"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSetName"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCpoolValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(',');
        wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleDefineClass"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("parent_slot"); wt(',');
        wk(JS_WK_INT); wt_id("bfunc_slot"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_INT); wt_id("class_flags"); wt(','); wk(JS_WK_INT); wt_id("ctor_slot"); wt(',');
        wk(JS_WK_INT); wt_id("proto_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleDefineMethod"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("obj_slot"); wt(',');
        wk(JS_WK_INT); wt_id("val_slot"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_INT); wt_id("op_flags"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleSetHomeObject"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("home_slot"); wt(',');
        wk(JS_WK_INT); wt_id("func_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleCloseLoc"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjToBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleBinopVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_INT); wt_id("b_slot"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCmpValNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_INT); wt_id("b_slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleBitopVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_INT); wt_id("b_slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleBinopValNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_DOUBLE); wt_id("num"); wt(',');
        wk(JS_WK_INT); wt_id("num_is_a"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleBinopValNumD"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("op"); wt(',');
        wk(JS_WK_INT); wt_id("a_slot"); wt(','); wk(JS_WK_DOUBLE); wt_id("num"); wt(',');
        wk(JS_WK_INT); wt_id("num_is_a"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleConcatAtomInt"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("b_slot"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    /* the single-instruction fallback (see the block comment above
       whale_step_emit): both a prototype here and a tcc_add_symbol, or TinyCC
       declares it implicitly and passes the arguments wrong */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepPushNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepPushSlot"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(',');
        wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepRun"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("pc_off"); wt(',');
        wk(JS_WK_INT); wt_id("n_pop"); wt(','); wk(JS_WK_INT); wt_id("n_push"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepOutIsNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleStepOutNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepOutSlot"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(',');
        wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepOutIsBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStepOutBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("i"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleStepClear"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("n"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjNew"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjBuildStore"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("arr_slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(',');
        wk(JS_WK_INT); wt_id("obj_slot"); wt(',');
        /* The atom list is `const int *` in the C declaration; the generated
           unit spells it `int *` like every other list it passes, which TCC
           accepts. It used to be missing here altogether - the call at the
           fused `a[i] = { ... }` site has always passed it, so the prototype
           and the call disagreed by one argument and TinyCC refused the whole
           unit ("[tokerr] failed at token ..."). Every function that stored
           an object literal straight into an array element stayed on the
           interpreter because of it. */
        wk(JS_WK_INT); wt('*'); wt_id("atoms"); wt(',');
        wk(JS_WK_INT); wt_id("n"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("nums"); wt(',');
        wk(JS_WK_UNSIGNED); wt_id("num_mask"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjBuild"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("atoms"); wt(',');
        wk(JS_WK_INT); wt_id("n"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("nums"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("slots"); wt(',');
        wk(JS_WK_UNSIGNED); wt_id("num_mask"); wt(',');
        wk(JS_WK_UNSIGNED); wt_id("val_mask"); wt(',');
        wk(JS_WK_UNSIGNED); wt_id("bool_mask"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjDefineNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjDefineBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("b"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt('*'); wt_id("JS_WhaleObjShape"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt('*'); wt_id("JS_WhaleObjFieldPtr"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("shape_io"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleObjValueNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt('*'); wt_id("v"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    /* The layout unpack calls this once per column. The prototype was missing, so
       TinyCC declared it implicitly and took the double result for an int - the
       call still linked and happened to be right only because the fields in the
       cases at hand were small integers. Exactly the trap the block below warns
       about; this one slipped through. */
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleObjFieldNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("shape_cache"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("ptr_cache"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjFieldVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("shape_cache"); wt(',');
        wk(JS_WK_VOID); wt('*'); wt('*'); wt_id("ptr_cache"); wt(',');
        wk(JS_WK_INT); wt_id("out_slot"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStructNew"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
        wt_id("const"); wk(JS_WK_INT); wt('*'); wt_id("atoms"); wt(',');
        wk(JS_WK_INT); wt_id("nslots"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleStructFieldNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStructSetNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleStructSetBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("atom"); wt(','); wk(JS_WK_INT); wt_id("b"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt('*'); wt_id("JS_WhaleStructDataPtr"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("len_out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleNativeEnsureSlot"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("atoms"); wt(','); wk(JS_WK_INT); wt_id("n"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleNativeSlotFieldNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("col"); wt(','); wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleNativeSlotPutNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("col"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleObjGet"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("k"); wt(')'); wt(';');
    /* Park a JSValue in a slot. The catch path uses it to move a pending
       exception into the handler's slot, so the prototype's JSValue parameter
       has to be declared or the argument goes in the wrong register. */
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt_id("JS_WhaleObjSlot"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("k"); wt(',');
        wt_id("JSValue"); wt_id("v"); wt(')'); wt(';');
    /* Raising. Without this prototype TinyCC declares it implicitly, the JSValue
       argument is passed as an int, and the generated code fails to parse - which
       is what an `implicit declaration of function 'JS_WhaleThrow'` warning next
       to `identifier expected` means. */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleThrow"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt_id("v"); wt(')'); wt(';');
    /* Packed arrays. Same warning as the object ones: a missing prototype here
       makes TinyCC declare the function implicitly, and then a double argument
       is passed as an int - the call still links and silently computes
       nonsense. */
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt('*'); wt_id("JS_WhaleArrPtr"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("len_out"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrNew"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrSetNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrSetBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("b"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrSetVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("val_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrGetVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("idx"); wt(','); wk(JS_WK_INT); wt_id("out_slot"); wt(')'); wt(';');
    /* Host calls. Declared like everything else: without a prototype TinyCC
       applies the C89 implicit declaration and a double argument goes to the
       wrong register - the call still links and silently computes nonsense. */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSlotNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("v"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleSlotNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSlotBool"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_INT); wt_id("b"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArgGetObj"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt_id("v"); wt(','); 
        wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArgGetVal"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt_id("v"); wt(','); 
        wk(JS_WK_INT); wt_id("slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleArrBind"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wt_id("JSValue"); wt('*'); wt_id("args"); wt(','); wk(JS_WK_INT); wt_id("idx"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjSlotCopy"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("src"); wt(',');
        wk(JS_WK_INT); wt_id("dst"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCallValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("func_slot"); wt(',');
        wk(JS_WK_INT); wt_id("argc"); wt(','); wk(JS_WK_INT); wt_id("arg_base"); wt(',');
        wk(JS_WK_INT); wt_id("ret_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleConstructValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("func_slot"); wt(',');
        wk(JS_WK_INT); wt_id("argc"); wt(','); wk(JS_WK_INT); wt_id("arg_base"); wt(',');
        wk(JS_WK_INT); wt_id("ret_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCallSelfValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
        wk(JS_WK_INT); wt_id("argc"); wt(','); wk(JS_WK_INT); wt_id("arg_base"); wt(',');
        wk(JS_WK_INT); wt_id("ret_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleConstructSelfValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
        wk(JS_WK_INT); wt_id("argc"); wt(','); wk(JS_WK_INT); wt_id("arg_base"); wt(',');
        wk(JS_WK_INT); wt_id("ret_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleCallMethodValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("func_slot"); wt(',');
        wk(JS_WK_INT); wt_id("this_slot"); wt(','); wk(JS_WK_INT); wt_id("argc"); wt(',');
        wk(JS_WK_INT); wt_id("arg_base"); wt(','); wk(JS_WK_INT); wt_id("ret_slot"); wt(')'); wt(';');
    wk(JS_WK_EXTERN); wt_id("JSValue"); wt_id("JS_WhaleExceptionValue"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(')'); wt(';');
    /* object-slot test hook (WHALE_OBJ_TEST). Declared like the rest: without a
       prototype TinyCC applies the C89 implicit declaration, and while the int
       return happens to land correctly in eax here, relying on that is the same
       mistake that made every `%` return 0 (see the fmod note below). */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleObjProbeFrom"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt_id("v"); wt(')'); wt(';');
    /* `%` lowers to fmod(). It has to be declared: without this TinyCC falls
       back to the C89 implicit declaration, takes the int return value from rax
       while the real result is in xmm0, and every `%` silently yields 0. */
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("fmod"); wt('(');
        wk(JS_WK_DOUBLE); wt_id("x"); wt(','); wk(JS_WK_DOUBLE); wt_id("y"); wt(')'); wt(';');
    /* memset for whole-loop Uint8Array fills (see whale_loop_memset_emit).
       Same implicit-declaration trap: the pointer return and the size_t
       argument both need a prototype. */
    wk(JS_WK_EXTERN); wk(JS_WK_VOID); wt('*'); wt_id("memset"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("s"); wt(','); wk(JS_WK_INT); wt_id("c"); wt(',');
        wk(JS_WK_UNSIGNED); wk(JS_WK_LONG); wk(JS_WK_LONG); wt_id("n"); wt(')'); wt(';');
    /* nonzero-count for whole-loop `if (arr[g]) acc++` reduction. */
    wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("JS_WhaleTAU8CountNZ"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("slot"); wt(',');
        wk(JS_WK_DOUBLE); wt_id("lo"); wt(','); wk(JS_WK_DOUBLE); wt_id("hi"); wt(')'); wt(';');
    /* the bitwise operators need JS ToInt32 semantics, not a C cast */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleToInt32"); wt('(');
        wk(JS_WK_DOUBLE); wt_id("d"); wt(')'); wt(';');
    /* reading a global (`get_var`); returns 0 when it is not a number */
    wk(JS_WK_EXTERN); wk(JS_WK_INT); wt_id("JS_WhaleGetGlobalNum"); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wk(JS_WK_INT); wt_id("atom"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("out"); wt(')'); wt(';');
    /* (The `whale_wwx64_call` declaration the wrapper needs when the direct
       emitter produced the core cannot live here: this whole preamble sits in
       the fold sink until the core's first commit, so it lands at or after
       `core_out_save` and would be discarded with the core. It is emitted
       after the truncation instead - see wt_core_decl.) */

    /* whale_jit_core_<n> works purely in doubles: every number is unboxed at the
       boundary. Self-recursion calls it directly, so the recursive fast path
       costs no boxing at all - only the engine entry does that.

       When the direct emitter already produced this core as machine code, the
       whole function (this signature, the declarations, the body and its
       epilogue) is emitted as usual and then thrown away in one truncation at
       `core_out_save` - see the note there. Emitting it anyway is deliberate:
       the walk that produces it is also what fills in the facts the wrapper
       needs (ret_is_bool, whale_ret_obj, args_obj, var_ref_used), so it has to
       run regardless. What is saved is TCC's parse of it, not ours.

       The preamble above is committed first: it is structural and belongs to
       the unit either way, and leaving it in the sink would put it *after*
       core_out_save and discard it along with the core. */
    if (whale_core_is_native || offline_start) {
        fold_commit(0);
        JS_WhaleTokSinkTruncate(0);
    }
    core_out_save = go_len;
    wk(JS_WK_STATIC); wk(JS_WK_DOUBLE); wt_id(whale_core_name); wt('(');
        wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
        wt_id("JSValue"); wt('*'); wt_id("args"); wt(',');
        wk(JS_WK_DOUBLE); wt('*'); wt_id("An"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(',');
        /* An array or object result cannot come back through the double return,
           so core writes the reference here; the numeric path leaves it
           undefined. */
        wt_id("JSValue"); wt('*'); wt_id("ret_obj"); wt(',');
        /* the closure slots, for reading a captured variable as a number */
        wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(')'); wt('{');
    /* Not initialised: `_cref` is only ever the out parameter of a self-recursive
       call, and those return numbers, so nothing reads it. Every statement here
       is one TinyCC spills, on every call. */
    wt_id("JSValue"); wt_id("_cref"); wt(';');
    /* The gosub return id. A finally block is entered through a gosub from every
       path that has to run it, and the interpreter's return address is a JS int
       on the operand stack - a value this generator cannot carry. Each site gets
       a compile-time id instead, and the matching `ret` dispatches on it. One
       int, and only for a function that has a gosub at all. */
    if (whale_gs_n > 0) {
        wk(JS_WK_INT); wt_id("_gs"); wt(';');
    }
    /* Closure-slot storage cells, fetched once in the prologue: get_var_ref
       and put_var_ref read and write through them directly. One per slot in
       the closure_var_count index space - see WHALE_VR_MAX. Declaring all of
       them unconditionally costs TinyCC a few symbol-table entries per unit and
       nothing at run time. */
    for (i = 0; i < WHALE_VR_MAX; i++) {
        char pb[16];

        snprintf(pb, sizeof pb, "_p%d", i);
        wt_id("JSValue"); wt('*'); wt_id(pb); wt(';');
    }
    /* The fresh struct's columns, set by JS_WhaleStructDataPtr right after
       JS_WhaleStructNew. Valid only while whale_str_fresh names this slot -
       no call, no jump target in between - which is exactly the run of
       initialiser stores a factory body is. */
    wt_id("JSValue"); wt('*'); wt_id("_sdp"); wt(';');
    /* The locals. The hottest numeric locals in a single call-free loop
       are pinned (write-through, so the home slot stays authoritative - see
       the ELS note in tccgen.c): loop-carried values then ride in xmm across
       the whole loop instead of crossing the memory bus twice per trip.
       The pool holds 4 (2 callee-saved xmm6/7, taken first and surviving
       calls, + 2 caller-saved; TCC's expression evaluation needs the rest);
       the pin decision is heat order, object and single-assignment locals
       excluded. _wv pins below compete for the same pool and lose (plain
       doubles when the pool is full) - loop-carried values outrank fold
       temporaries. */
    {
        int pin[4] = { -1, -1, -1, -1 };
        int heat[4] = { 0, 0, 0, 0 };

        if (info->loop_count == 1 && !whale_loop_has_call) {
            int d;

            for (d = 0; d < var_count && d < WHALE_JIT_MAX_SLOTS; d++) {
                int h, s;

                if (whale_dbg_env("WHALE_PIN_DBG"))
                    fprintf(stderr, "[pin] d=%d heat=%d obj=%d lo_c=%d\n",
                            d, whale_loop_heat[d],
                            d < WHALE_JIT_MAX_SLOTS ? whale_loc_obj[d] : -1,
                            d < WHALE_JIT_MAX_SLOTS ? whale_lo_c[d] : -1);
                if (d < WHALE_JIT_MAX_SLOTS && whale_loc_obj[d])
                    continue;
                if (d < WHALE_JIT_MAX_SLOTS && whale_lo_c[d])
                    continue;
                h = whale_loop_heat[d];
                if (h < 3)
                    continue;
                for (s = 0; s < 4; s++) {
                    if (h > heat[s]) {
                        int t;

                        for (t = 3; t > s; t--) {
                            heat[t] = heat[t - 1];
                            pin[t] = pin[t - 1];
                        }
                        heat[s] = h;
                        pin[s] = d;
                        break;
                    }
                }
            }
        }
        for (i = 0; i < var_count; i++) {
            int s, ispinned = 0;

            for (s = 0; s < 4; s++)
                if (i == pin[s]) {
                    ispinned = 1;
                    break;
                }
            if (ispinned)
                wk(JS_WK_REGISTER);
            wk(JS_WK_DOUBLE); wt_slot("L", i); wt('='); wt_int(0); wt(';');
        }
    }
    /* Int-region mirrors: one C `int` per mirrored local, zero-initialised
       with the rest. Only when exactly one int-region was recognised (the
       whale_int_ok gate above); otherwise nothing names them and the stores
       would be pure per-call tax. `I<d>` is free (no other prefix uses it). */
    if (whale_int_ok) {
        for (i = 0; i < var_count && i < WHALE_JIT_MAX_SLOTS; i++) {
            if (whale_int_mirror[i]) {
                wk(JS_WK_INT); wt_slot("I", i); wt('='); wt_int(0); wt(';');
            }
        }
    }
    /* ELS spill slots: `register double` locals for the hottest materialised
       values inside loops. Declared ONLY when they can be used - a function
       with no loops (recursive fib) or with calls in its loops must not pay
       8 zero-init stores per call for slots nothing will ever name; nested
       loops are also out. FOUR carry `register` (the pin pool holds 4: 2
       callee-saved + 2 caller-saved, 4 of the 8-deep pool left for TCC's
       expression evaluation - the old 2-pin budget grew with the pool). The
       rest are plain doubles. Conditions match fold_materialize()'s
       assignment. */
    if (info->loop_count == 1 && !whale_loop_has_call) {
        for (i = 0; i < WHALE_VPIN_MAX; i++) {
            if (i < 4)
                wk(JS_WK_REGISTER);
            wk(JS_WK_DOUBLE); wt_slot("_wv", i); wt('='); wt_int(0); wt(';');
        }
    }
    if (whale_dbg_env("WHALE_STR_DBG")) {
        int cols = whale_layout_from_sites(whale_field_sites, whale_field_sites_n,
                                           whale_str_atoms, WHALE_ATOM_MAX,
                                           info->prefer_gcc ? 0 : 40);
        int si;

        fprintf(stderr, "[str-table] blen=%d sites=%d mono=%d cols=%d atoms=[",
                info->byte_code_len, whale_field_sites_n,
                whale_sites_mono(whale_field_sites, whale_field_sites_n), cols);
        for (si = 0; si < cols; si++)
            fprintf(stderr, "%s%s", si ? "," : "",
                    JS_AtomToCString(ctx, whale_str_atoms[si]));
        fprintf(stderr, "] site_pos=[");
        for (si = 0; si < whale_field_sites_n; si++)
            fprintf(stderr, "%s%d", si ? "," : "", whale_field_sites[si]);
        fprintf(stderr, "]\n");
    }
    /* The struct-column variables. Declared only when the function can use
       them (field accesses or object-holding locals, both known from the
       pre-scan): a pure numeric function like recursive fib must not pay 32
       zero-init stores per call for columns nothing will ever name - at
       ~240M calls (fib(26)x20) that was the 7ms-to-20ms gap. The gate covers
       every use (unboxed-struct paths all require a field site or an object
       local first), so no `Lundeclared` divergence like vnode_build's. */
    {
        int need_cols = (whale_field_sites_n > 0);
        int d;

        if (!need_cols) {
            for (d = 0; d < var_count && d < WHALE_JIT_MAX_SLOTS; d++)
                if (whale_loc_obj[d]) {
                    need_cols = 1;
                    break;
                }
        }
        /* The column pool. Every laid-out object in the function draws its
           columns from here, so this is sized per object slot, not per function:
           two objects with a few fields each used to compete for the same 32
           names, and the second one fell back to the heap (measured: one object
           with four fields 3ms, two objects with two fields each 38ms).

           Declared in two runs - C* then D* - because a variable name carries the
           prefix; wt_col() maps a pool index onto the right one. */
        {
            /* The pool must hold one range per laid-out object, each as wide as
               that object's own field count. The per-literal sets are known here
               (pass 1 ran already), so this is the exact requirement rather than
               a guess: `q={a}; p={b,q}; v={c,p}` needs 1+2+2 = 5 columns, and
               reserving 2 per object (the old rule) refused the third literal
               outright - the whole function then fell back to the interpreter.

               A function that also fills an object arriving from a call (the
               `put_loc` fill path) reserves one more layout's worth for it: the
               fill's field set is the access-site union, not a literal's. */
            int pool = 0, oi, fill_extra = 0;

            for (oi = 0; oi < whale_obj_atoms_cnt; oi++)
                pool += whale_obj_atoms_n[oi];
            if (whale_field_sites_n > 0)
                fill_extra = whale_layout_from_sites(whale_field_sites,
                                                     whale_field_sites_n,
                                                     whale_str_atoms, WHALE_ATOM_MAX,
                                                     info->prefer_gcc ? 0 : 40);
            if (whale_obj_atoms_cnt == 0)
                pool = fill_extra;
            else
                pool += fill_extra;
            if (pool < 1)
                pool = 1;
            /* Room for an inlined factory's columns. A factory body is inlined
               into a caller that has no layout of its own, and its object
               literal becomes that caller's frame columns (whale_inline_body's
               inline_cols). The names are only known once the emit pass reaches
               the call site - the prologue runs long before that - so the pool
               has to be sized for the largest body the inliner accepts rather
               than for the literals the scan pass saw. Without this the columns
               were never declared and the generated code named `C1` out of
               nowhere, which TinyCC reports as an undeclared identifier.

               Costs WHALE_ATOM_MAX uninitialised doubles in the frame of any
               function that lays out an object; the alternative is refusing
               every inlined factory in a caller that also has a literal. */
            pool += WHALE_ATOM_MAX;
            if (pool > WHALE_ATOM_MAX * 2)
                pool = WHALE_ATOM_MAX * 2;
            whale_col_declared = pool;
            /* Zeroed only when this function can actually name a column. Both
               sites that build a layout (the main-loop literal arm and the
               inlined-factory arm) write `sp[k] = 0` and `C<k> = 0` before
               anything reads them, so these stores were redundant - and they are
               not free: TinyCC emits one store per statement and a recursive
               function pays them on every call. Measured on fib(26)x20 (8M
               calls, no field site anywhere): the declarations cost nothing,
               the 33 `= 0` stores cost 165ms -> 113ms. The names stay declared
               because whale_inline_body can still claim a range for a factory it
               inlines into a caller that has no layout of its own. */
            for (i = 0; i < WHALE_ATOM_MAX * 2; i++) {
                whale_str_L[i] = i;
                if (i < pool) {
                    wk(JS_WK_DOUBLE); wt_col(i);
                    if (need_cols) {
                        wt('='); wt_int(0);
                    }
                    wt(';');
                }
            }
        }
    }
    /* All of the generator's scratch state in one zero-initialised block: the
       value slots (stack_size plus the spare names fold_materialize() hands out,
       see whale_vname) and the per-slot caches. Declaring these as individual
       variables cost one statement each, and TinyCC spills at every statement -
       a short function spent nearly all of its time in its own prologue. */
    /* The tail has to cover every name fold_materialize can hand out. That
       count is bounded by how many statements the function has, which is
       bounded by its bytecode length: one materialisation needs at least one
       opcode, so `len` is a safe upper bound and a large function gets a large
       tail instead of being refused. WHALE_VSER_MAX stays as the floor so the
       canonical per-slot names (WHALE_CANON_BASE + k, mapped back to
       WHALE_VSER_MAX + k) always fit.

       When the direct emitter took the core over, the core is machine code and
       nothing in the wrapper names a value slot - so `_wsv` is not emitted at
       all. That is what lets a function larger than the stack-probe limit
       compile: the limit exists only because `_wsv` is a stack array, and it is
       only needed when the core is C. */
    whale_canon_base = WHALE_INLINE_EXTRA + WHALE_VTAIL(len);
    if (!whale_core_is_native) {
        wk(JS_WK_DOUBLE); wt_id("_wsv"); wt('[');
        wt_int(stack_size + whale_canon_base + WHALE_CANON_MAX);
        wt(']'); wt(';');
    }
    /* Staging for a fused literal build: the numeric field values, in field
       order. Bare and uninitialised like _wsv - every entry is written before
       JS_WhaleObjBuild reads it. */
    wk(JS_WK_DOUBLE); wt_id("_wb"); wt('['); wt_int(WHALE_ATOM_MAX); wt(']'); wt(';');
    /* The rest lives in one zero-initialised block, but only the groups this
       function can touch: field caches (object work), call slots (calls),
       TAU8 caches (array access). Each group is load-bearing-zero only when
       present (fv[] == 0 means "uncached"), so absent groups simply vanish -
       a pure numeric function like fib keeps nothing but _wsv[]. */
    {
        int need_field = 0, d;
        int need_reuse = 0, hh;
        /* A function that returns an object and has no field-access site (a pure
           factory: `createElement`, `makeProps`) still uses `_wsc.wa` to hand the
           layout to JS_WhaleStructNew. Without this the declaration gate below
           skipped `_wsc` entirely and TinyCC rejected the unit, so the one shape
           every React/Vue render pass is built from stayed interpreted. */
        int need_wa = whale_ret_obj_g && whale_def_atoms_n > 0;

        need_field = (whale_field_sites_n > 0);
        if (!need_field) {
            for (d = 0; d < var_count && d < WHALE_JIT_MAX_SLOTS; d++)
                if (whale_loc_obj[d]) {
                    need_field = 1;
                    break;
                }
        }
        for (hh = 0; hh <= len; hh++)
            if (whale_loop_reuse[hh].ok) {
                need_reuse = 1;
                break;
            }
        /* An inlined factory builds its struct through `_wsc.wa`, and the body
           is lowered after this prologue - so whether that is needed cannot be
           known here. Publish what this prologue actually declared, and let the
           inliner refuse a struct-building body when the field is absent (see
           whale_inline_wa_ok). Guessing wrong is not a slow path: TinyCC
           rejects the whole unit ("field not found: wa") and the function
           silently stays interpreted. */
        whale_gen_has_wa = (need_field || need_wa || whale_has_array || need_reuse);
        whale_gen_has_field = need_field;
        if (whale_gen_has_wa)
            need_wa = 1;
        if (need_field || need_wa || whale_has_array || need_reuse) {
            wk(JS_WK_STRUCT); wt('{');
            if (need_field || need_wa) {
                /* the atoms of the layout being built, handed to JS_WhaleStructNew */
                wk(JS_WK_INT); wt_id("wa"); wt('['); wt_int(WHALE_ATOM_MAX); wt(']'); wt(';');
            }
            if (need_field) {
                wk(JS_WK_VOID); wt('*'); wt_id("fs"); wt('['); wt_int(WHALE_FIELD_CACHE); wt(']'); wt(';');
                wt_id("JSValue"); wt('*'); wt_id("fp"); wt('['); wt_int(WHALE_FIELD_CACHE); wt(']'); wt(';');
                wk(JS_WK_INT); wt_id("fver"); wt(';');
                wk(JS_WK_INT); wt_id("fv"); wt('['); wt_int(WHALE_FIELD_CACHE); wt(']'); wt(';');
                /* unboxed struct presence flags, one per layout slot */
                wk(JS_WK_UNSIGNED); wt_id("char"); wt_id("sp"); wt('['); wt_int(WHALE_STRUCT_SLOTS * WHALE_ATOM_MAX); wt(']'); wt(';');
            }
            /* slot-cache generation: cleared whenever a local takes an
               object/array value (the slot may hold an array next) and read
               by the TAU8 resolve, so it belongs to either group. */
            wk(JS_WK_INT); wt_id("oi"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
            if (whale_has_array) {
                wt_id("JSValue"); wt('*'); wt_id("ap"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
                wk(JS_WK_DOUBLE); wt_id("an"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
                wk(JS_WK_INT); wt_id("ai"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
                wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt_id("op"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
                wk(JS_WK_DOUBLE); wt_id("on"); wt('['); wt_int(WHALE_OBJ_SLOTS); wt(']'); wt(';');
            }
            /* in-loop object-reuse marks, one per reused build (4 cap): 0 means
               "not built yet this call", so the first trip builds and later
               trips only store values. Inside the zeroed _wsc like the rest. */
            if (need_reuse) {
                wk(JS_WK_INT); wt_id("ru"); wt('['); wt_int(4); wt(']'); wt(';');
            }
            wt('}'); wt_id("_wsc"); wt('='); wt('{'); wt_int(0); wt('}'); wt(';');
            /* 1, because a cached fv[] of 0 (from that zero initialiser) must not look
               like the current generation. */
            if (need_field) {
                wt_id("_wsc"); wt('.'); wt_id("fver"); wt('='); wt_int(1); wt(';');
            }
        }
    }
    /* Per-property-access cache for object literals: the shape the property was
       resolved against and the address of its value. One pair per access site,
       and a site always touches the same property, so this is a compile-time
       constant. */

    /* per-object-slot typed-array cache: base pointer, element count, and a flag
       so the pointer is fetched once per run rather than per element */
    /* op/on/oi are covered by the state block above */
    for (i = 0; i < arg_count; i++) {
        /* A parameter that travels in an object slot has no A<i>: the wrapper
           binds it into the slot and never writes An[i]. */
        if (args_used[i] && !whale_arg_in_slot(i)) {
            wk(JS_WK_DOUBLE); wt_slot("A", i); wt('='); wt_id("An"); wt('['); wt_int(i); wt(']'); wt(';');
        }
    }
    /* Closure slots this reading reads as values: parked once here, in the
       structural prologue. The captured value cannot change during the call -
       the same fact the entry's self-check relies on - so re-parking per read
       was one helper call and one dup per loop iteration for nothing. */
    for (i = 0; i < WHALE_VR_MAX; i++)
        whale_vr_slot[i] = -1;
    for (i = 0; i < WHALE_VR_MAX; i++) {
        if (!var_ref_val[i])
            continue;
        if (var_ref_written[i]) {
            /* Written in the body: nothing parked once at entry can stay
               current - each read fetches the cell at its own point. */
            continue;
        }
        if (whale_objs >= WHALE_CALL_BASE) {
            whale_objs = WHALE_CALL_BASE;   /* no room: refuse the function */
            { whale_out_line = __LINE__; goto out; }
        }
        whale_vr_slot[i] = whale_objs++;
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefGetObj"); wt('(');
        wt_id("ctx"); wt(','); wt_id("var_refs"); wt(','); wt_int(i); wt(',');
        wt_int(whale_vr_slot[i]); wt(')'); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    }
    /* Closure slots read or written as values: fetch the storage cell once.
       get_var_ref / put_var_ref then run as tag-checked loads and stores
       through the pointer - `n = n + 1` inside a compiled closure loop costs
       a load, an add and a store, with no helper call in sight. */
    for (i = 0; i < WHALE_VR_MAX; i++) {
        if (!var_ref_rw[i])
            continue;
        wk(JS_WK_IF); wt('('); wt('!'); wt('('); wt_slot("_p", i); wt('=');
        wt_id("JS_WhaleVarRefPval"); wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
        wt_int(i); wt(')'); wt(')'); wt(')'); wt('{');
        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    }
    /* Stack-overflow check at the CORE entry, for a function that recurses
       into itself. It used to sit at every self-call site - two per call for
       fib - and each one is an out-of-line helper call. One check per entry
       protects exactly as much: a self-call goes straight to the core, so the
       core's own entry is the first thing that runs, and it runs once per
       level.

       The wrapper above already checks before the first entry, so this is
       only needed when the function can re-enter itself. */
    if (whale_gen_self_ref) {
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCheckStack");
        wt('('); wt_id("ctx"); wt(')'); wt(')');
        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
    }
    fold_commit(0);     /* the whole implicit prologue is structural */

    for (i = 0; i < var_count; i++)
        loc_slot[i] = -1;

    /* Slots for the arguments that travel as objects. Handed out before the body
       is generated so the entry unboxing and every `get_arg` agree on the number,
       and (like every other slot) numbered below the call scratch area. */
    for (i = 0; i < arg_count; i++) {
        arg_obj_slot[i] = -1;
        if (whale_dbg_env("WHALE_ARG_DBG")) fprintf(stderr, "[argslot] i=%d args_obj=%d objs=%d argc=%d varc=%d len=%d\n", i, args_obj[i], whale_objs, arg_count, var_count, len);
        if (args_obj[i] || args_arr[i] || args_val[i]) {
            if (whale_objs >= WHALE_CALL_BASE) {
                whale_objs = WHALE_CALL_BASE;   /* no room: refuse the function */
                { whale_out_line = __LINE__; goto out; }
            }
            arg_obj_slot[i] = whale_objs++;
        }
    }

    /* How long an expression may grow before it is forced into a variable.

       It was tempting to raise this for functions with no object work, on the
       theory that they have no pinned registers to compete with. Measured: 32
       against 24 gives bitops 143ms against 157, but nested 92 against 84 and
       locals 104 against 98 - a wash, and 48 is worse than both. TinyCC spills at
       every statement, so a longer expression is not free. The ceiling stays where
       it was measured. */
    whale_expr_max = 24;
#ifdef WHALE_DEBUG
    if (getenv("WHALE_EXPR_MAX"))
        whale_expr_max = atoi(getenv("WHALE_EXPR_MAX"));
#endif
    whale_inline_max = 40;
#ifdef WHALE_DEBUG
    if (getenv("WHALE_INLINE_MAX"))
        whale_inline_max = atoi(getenv("WHALE_INLINE_MAX"));
#endif
    if (whale_dbg_env("WHALE_EXPR_DBG"))
        fprintf(stderr, "[expr] blen=%d sites=%d call=%d max=%d\n",
                info->byte_code_len, whale_field_sites_n, whale_has_call,
                whale_expr_max);

    sp = 0;
    if (whale_dbg_env("WHALE_OP_DBG")) {
        int k;

        fprintf(stderr, "[targets] len=%d:", len);
        for (k = 0; k < len; k++)
            if (targets[k])
                fprintf(stderr, " %d", k);
        fprintf(stderr, "\n");
    }
    /* Loop rotation: a loop the bytecode opens with a forward goto over its own
       body has its body reachable only from the back edge. Emitting it where it
       sits means its first visit happens on the dead path after the goto, where
       dead_edge suppresses the snapshot write - so put_loc has no type for its
       operand and refuses the whole function. `for (v of arr)` is exactly that
       shape:

           for_of_start; goto cont; body: put_loc; ...;
           cont: for_of_next; if_false body

       So the continuation is emitted first and the body is emitted when the
       back edge that reaches it is emitted, then the scan resumes after that
       back edge. One entry per nesting level. */
    int whale_rot_body[8], whale_rot_cont[8], whale_rot_inbody[8];
    int whale_rot_n = 0;
    int whale_rot_resume_pos[8], whale_rot_resume_sp[8];
    int whale_rot_resume_unreach[8], whale_rot_resume_sj[8];
    whale_rot_saved = calloc(8, (size_t)state_len * sizeof(whale_ty_t));

    if (!whale_rot_saved)
        { whale_out_line = __LINE__; goto out; }

    for (pos = 0; ; ) {
        int op, sz, ta, tb, t;

        /* The rotated body has run into the continuation it falls through to in
           bytecode order: jump there instead, and resume the scan where the
           back edge interrupted it. */
        if (whale_rot_n > 0 && whale_rot_inbody[whale_rot_n - 1] &&
            pos >= whale_rot_cont[whale_rot_n - 1]) {
            int lvl = whale_rot_n - 1;

            if (!unreachable) {
                int rfm;

                /* Same rule as any other jump: a pending local expression is
                   not stored anywhere at run time, and this edge skips the
                   code that would have stored it. The flush runs before the
                   mark - it materialises through the fold sink, and a mark
                   taken earlier makes the commit copy that range a second time
                   (measured: `L0 = (L0 + _wsv[2]);` emitted twice). */
                local_flush_all(var_count);
                whale_comma_close();
                int tgt = whale_rot_cont[lvl];
                if (!whale_reconcile_backedge(tgt, snap + (size_t)tgt * state_len,
                                              cur, var_count))
                    { whale_out_line = __LINE__; goto out; }
                rfm = fold_mark();
                wk(JS_WK_GOTO); wt_slot("L", tgt); wt(';');
                fold_commit(rfm);
            }
            whale_rot_inbody[lvl] = 0;
            whale_rot_n--;
            pos = whale_rot_resume_pos[lvl];
            sp = whale_rot_resume_sp[lvl];
            unreachable = whale_rot_resume_unreach[lvl];
            whale_selfjump_tgt = whale_rot_resume_sj[lvl];
            memcpy(cur, whale_rot_saved + (size_t)lvl * state_len, (size_t)state_len * sizeof(whale_ty_t));
            continue;
        }
        if (pos >= len)
            break;
        op = pc[pos];
        sz = whale_op_size_of(op);

        if (getenv("WHALE_SP_DBG")) {
            int q;

            fprintf(stderr, "[sp] pos=%d op=%d (%s) sp=%d loc=", pos, op,
                    whale_op_name(op), sp);
            for (q = 0; q < var_count && q < 8; q++)
                fprintf(stderr, "%d,", cur[q]);
            fprintf(stderr, " stk=");
            for (q = 0; q < sp && q < 8; q++)
                fprintf(stderr, "%d,", cur[var_count + q]);
            fprintf(stderr, "\n");
        }

        /* The foldable-constant marker describes the value pushed by the
           instruction immediately before a define_field. Any other opcode in
           between may reuse the slot, so the marker is dropped here; only
           define_field reads it. Without this a stale slot number matched a
           later value's slot and the define folded a garbage atom into the
           field (a crash, not a wrong number). */
        if (op != OP_define_field) {
            whale_const_kind = WHALE_CONST_NONE;
            whale_const_slot = -1;
        }
        int k1 = 0, i1 = 0, k2 = 0, i2 = 0;
        int l1 = 0, l2 = 0, ok1, ok2 = 0, p2 = 0;
        int t1 = 0, t2 = 0;
        int c1 = 0, c2 = 0;
        double cv1 = 0, cv2 = 0;

        /* Int-region entry guard, emitted once before the first opcode: a
           parameter bound is unproven, and `I<g>++` past INT_MAX is UB while
           JS would carry on as a double. One test per call (never in the
           loop), and on the cold path the whole function deopts to the
           interpreter - which is where an unproven function would have run
           anyway. Literal bounds were capped at 2^30 during recognition, so
           they need no guard. */
        if (pos == 0 && whale_int_ok && whale_int_need_guard) {
            int fm = fold_mark();

            wk(JS_WK_IF); wt('(');
            wt_id("An"); wt('['); wt_int(whale_int_k_arg); wt(']');
            wt_op(JS_OP_GT); wt_num(1073741824.0);
            wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
            fold_commit(fm);
        }
        /* Initialise mirrors on each fallthrough into this loop, before its
           head label. A nested induction variable starts at zero again on
           every outer iteration, even though its C declaration runs once.
           Flush deferred stores while they still target the double locals. */
        if (whale_int_ok && pos == whale_int_head) {
            int dd;

            whale_comma_close();
            local_flush_all(var_count);
            whale_comma_close();
            whale_int_in = 1;

            for (dd = 0; dd < var_count && dd < WHALE_JIT_MAX_SLOTS; dd++) {
                int fm;

                if (!whale_int_mirror[dd])
                    continue;
                fm = fold_mark();
                wt_slot("I", dd); wt('=');
                if (dd == whale_int_g) {
                    wt_int(0); /* the recogniser proved g = 0 */
                } else {
                    wt('('); wk(JS_WK_INT); wt(')'); wt_slot("L", dd);
                }
                wt(';');
                fold_commit(fm);
            }
        }

        /* A loop head opens a buffer for its body; the back edge closes it.
           The head label goes inside the buffer, because that is where the back
           edge jumps to. Nesting uses the loop stack. */
        if (loop_back[pos] >= 0) {
            loop_begin(pos, loop_back[pos]);
            /* A new loop body starts: no presence flag is proven on entry -
               the back edge re-runs the body, and a flag proven on one trip
               says nothing about the next. Set after loop_begin, which is
               what fixes the depth. */
            whale_sp_reset();
        }

        /* dead code after an unconditional return/goto is not emitted */
        if (unreachable && !targets[pos]) {
            pos += sz;
            continue;
        }
        /* Whether the state in cur[] at this point came from dead code. A
           target that is already seen has a live snapshot from the edge that
           jumped here; merging the dead path's state into it invents a
           conflict out of an edge that can never execute. Measured: the catch
           handler of `try { ... } catch (e) { ... }` is reached by the throw
           edge with the exception in a VAL slot, while the linear scan walks
           in after the try's `return` with a NUM left on the stack. The merge
           turned the exception slot into UNKNOWN and the handler's put_loc0
           then refused the whole function. */
        int dead_edge = unreachable;
        if (targets[pos])
            unreachable = 0;
        /* The handler record is spent the moment the exception is delivered to
           it: the interpreter pops the catch offset while unwinding (see the
           exception path in JS_CallInternal). Leaving it on this compile-time
           stack made a `throw` inside a handler jump back to that same handler
           - the finally rethrow of `try/catch/finally` is `gosub; throw`, so
           the throw went to its own handler, which ran the finally again and
           came back to the throw: an endless loop. Only the top record is
           popped: a lower one belongs to an enclosing handler that is still
           active. */
        if (whale_catch_depth > 0 && whale_handlers[whale_catch_depth - 1].target == pos)
            whale_catch_depth--;
        handler = whale_catch_depth ? &whale_handlers[whale_catch_depth - 1] : NULL;
        /* A basic-block boundary: the value of every deferred local has to be in
           its variable again, because the code that reaches this point may not
           be the code that set the pending expression. A join also ends the
           straight-line segment the presence-flag dedup reasons about: a flag
           proven on one incoming edge is not proven on the other. */
        if (targets[pos]) {
            /* A label cannot sit inside a comma sequence: `a = 1, b = 2, L:
               c = 3;` is not C, and TinyCC reports it as `'L23' undeclared`
               because the label is parsed as an expression operand. The close
               has to come BEFORE local_flush_all: that call materialises
               pending locals through whale_comma_continue(), which writes the
               `,` into the output - closing afterwards leaves the comma
               already there and the label lands behind it (measured: cf_while
               emitted `L0=(L0+0), L0=(L0+1), L23: L1=(L1+1);`). */
            whale_comma_close();
            local_flush_all(var_count);
            whale_sp_reset();
        }
        /* The fresh-struct window closes at any boundary a jump can reach or
           any call: past either, the object in the slot may not be the one
           JS_WhaleStructDataPtr resolved. */
        if (whale_str_fresh >= 0 && (targets[pos] || whale_is_call_op(pc[pos])))
            whale_str_fresh = -1;

        cur[state_len - 1] = (whale_ty_t)sp;
        if (targets[pos]) {
            if (seen[pos] && !dead_edge) {
                size_t base = (size_t)pos * state_len;
                int snap_sp = snap[base + state_len - 1];
                int live = var_count + ((snap_sp < sp) ? snap_sp : sp);
                int k, differ = 0;

                for (k = 0; k < live; k++) {
                    whale_ty_t sv = snap[base + k];
                    whale_ty_t cv = cur[k];

                    if (sv == cv)
                        continue;
                    /* WHALE_T_I32 is an optimisation hint, not a value: an I32 on
                       one edge and a plain number on the other are the same thing
                       here, so merge them down to the plain number. Treating the
                       difference as a conflict refused to compile the whole
                       function - which is how `acc` (NUM down one branch of an
                       `if`, I32 down the other) lost bitops to the interpreter.
                       IBIT rides the same arms: a bare-int hint merges down too. */
                    if (sv == WHALE_T_I32 || sv == WHALE_T_ICONST ||
                        sv == WHALE_T_IBIT) {
                        if (whale_type_is_num(cv)) {
                            snap[base + k] = WHALE_T_NUM;
                            continue;
                        }
                    }
                    if (cv == WHALE_T_I32 || cv == WHALE_T_ICONST ||
                        cv == WHALE_T_IBIT) {
                        if (whale_type_is_num(sv)) {
                            snap[base + k] = WHALE_T_NUM;
                            continue;
                        }
                    }
                    /* Two object-like types in the very same slot: the object is
                       the one the slot holds either way, and the only thing that
                       can disagree is whether the layout columns still describe it.
                       A struct on one edge means they were read from the object
                       that edge had; a plain value on the other means a new object
                       was stored over it. The columns are stale then, so the merge
                       has to keep the non-struct reading - which is exactly the
                       "fall back to the map" path, and correct.

                       This is the shape of `st = setField(st, i % 11)`: the entry
                       edge lays `st` out in slot 0 (`var st = {a:0,...}`), the back
                       edge stores setField's result in the same slot, and the two
                       meet as STRUCT(0) against VAL(0). Treating that as a conflict
                       is what refused `step` - twice over, before the object slots
                       were unified and after. */
                    /* A struct reading cannot survive a downgrade: the columns
                       are the storage, so the edge that carried the struct never
                       wrote the C variable the other edge wrote. Merging the two
                       to UNKNOWN then reads that variable on the struct edge and
                       answers the other edge's value. Measured: `for (...) r =
                       g(i); return r.v` with g inlined as a struct - the loop
                       head merged NUM(0) against STRUCT and `r.v` answered 0.
                       Refuse the function instead; the interpreter is correct. */
                    if ((WHALE_IS_STRUCT(sv) || WHALE_IS_STRUCT(cv)) && sv != cv) {
                        if (whale_dbg_env("WHALE_MERGE_DBG"))
                            fprintf(stderr, "[merge-struct-refuse] pos=%d slot=%d prev=%d now=%d\n",
                                    pos, k, sv, cv);
                        differ = 1;
                        break;
                    }
                    if (WHALE_IS_OBJLIKE(sv) && WHALE_IS_OBJLIKE(cv) &&
                        WHALE_SLOT(sv) == WHALE_SLOT(cv)) {
                        /* At a loop head the snapshot holds the entry edge and
                           cur the back edge: the back edge's store is newer, so
                           keep it (this is the setField shape above). Anywhere
                           else (a branch join inside the body) both edges are
                           new values in different representations - columns on
                           one side, slot identity on the other - and neither
                           reading is correct for the other edge: refuse. That
                           shape (e.g. `o = o1` filling columns on one branch,
                           `o = o2` copying the slot on the other) silently read
                           the stale slot before. */
                        if (loop_back[pos] >= 0) {
                            if (WHALE_IS_STRUCT(sv) && !WHALE_IS_STRUCT(cv))
                                snap[base + k] = cv;
                            else if (!WHALE_IS_STRUCT(sv) && WHALE_IS_STRUCT(cv))
                                snap[base + k] = sv;
                        } else if ((WHALE_IS_STRUCT(sv) || WHALE_IS_STRUCT(cv)) &&
                                   sv != cv) {
                            if (whale_dbg_env("WHALE_MERGE_DBG"))
                                fprintf(stderr, "[merge-obj-refuse] pos=%d slot=%d prev=%d now=%d\n",
                                        pos, k, sv, cv);
                            differ = 1;
                            break;
                        }
                        if (whale_dbg_env("WHALE_MERGE_DBG"))
                            fprintf(stderr, "[merge-obj] pos=%d slot=%d prev=%d now=%d -> %d\n",
                                    pos, k, sv, cv, snap[base + k]);
                        continue;
                    }
                    if (sv == WHALE_T_UNKNOWN) {
                        snap[base + k] = cv; /* optimistic merge */
                    } else if (cv != WHALE_T_UNKNOWN) {
                        /* Two edges disagree about what this slot holds. Dropping
                           the whole function is the wrong answer: the slot's type
                           is unknown from here on, and every consumer of an
                           unknown slot already refuses and hands that single
                           instruction to the step path (see the WHALE_T_UNKNOWN
                           guards in the get_loc / put_loc arms).

                           Refusing instead is what kept most top-level scripts
                           interpreted - WhaleNode's census counted 27 of 60
                           failures at this one line, including `console.log(1+1)`.
                           The shape it reported was `prev=1 (NUM)` against
                           `now=184 (VAL(10))`: the same stack slot is a number
                           down one edge and a parked value down the other.

                           The one thing that must not survive the downgrade is a
                           struct reading: WHALE_IS_STRUCT slots carry layout
                           columns, and an unknown type does not stop the field
                           arms from trusting a column that the other edge never
                           wrote. Those are handled above and still refuse. */
                        if (getenv("WHALE_MERGE_DBG"))
                            fprintf(stderr, "[merge] pos=%d slot=%d (of %d) "
                                    "prev=%d now=%d -> UNKNOWN varc=%d sp=%d snap_sp=%d len=%d\n",
                                    pos, k, live, sv, cv, var_count, sp, snap_sp, len);
                        snap[base + k] = WHALE_T_UNKNOWN;
                    }
                }
                if (differ)
                    { whale_out_line = __LINE__; goto out; }
            } else if (!seen[pos] && !dead_edge) {
                seen[pos] = 1;
                memcpy(snap + (size_t)pos * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
            }
            /* A jump target's state comes from the edges that reach it, not from the
               linear scan: restoring the snapshot is what puts `sp` back after dead
               code was skipped (e.g. an else-branch sitting right after the goto).

               The snapshot may be empty: a target whose only incoming edge is a
               backward jump the scan has not reached yet (`for (v of arr)` opens
               with for_of_start; goto L; L_body: put_loc) is first visited from
               the dead code after the goto, and dead_edge suppresses the write.
               The engine's own stack-size pass knows the answer - use it instead
               of the zeroed snapshot, which set sp to 0 and made put_loc report
               a stack underflow. */
            if (seen[pos] ||
                (info->stack_level && pos < info->stack_level_len &&
                 info->stack_level[pos] != 0xffff)) {
                memcpy(cur, snap + (size_t)pos * state_len, (size_t)state_len * sizeof(whale_ty_t));
                sp = cur[state_len - 1];
            }
            if (!seen[pos] && info->stack_level &&
                pos < info->stack_level_len &&
                info->stack_level[pos] != 0xffff)
                sp = info->stack_level[pos];
            /* A basic-block boundary: every live stack slot has to become a real
               variable again, because the expressions that produced them belong
               to the block that just ended - and it has to be the *canonical*
               variable for that slot, or the edge that jumped here wrote a name
               this edge never reads (see fold_materialize_live). Slots that carry
               a value - an object, an array, a parked value, a laid-out struct -
               are skipped: their "type" is the slot number, there is no expression
               to materialise, and asking for one emits `v[k] = () ;`, which TinyCC
               refuses. That is exactly the shape a `catch` produces, since it parks
               undefined where the handler will look for the exception. */
            if (whale_selfjump_tgt == pos && whale_selfjump_buf == whale_out_len &&
                *whale_out_len == whale_selfjump_after) {
                *whale_out_len = whale_selfjump_before;   /* the jump was the last emission */
                whale_selfjump_tgt = -1;
            }
            /* Two closes, for two different producers. local_flush_all() (at
               the top of this block) and fold_materialize_live() both
               materialise through the comma machinery, and each re-opens the
               sequence after closing it - so the label has to be preceded by
               a close that nothing can undo. */
            whale_comma_close();
            fold_materialize_live(sp, cur, var_count);
            whale_comma_close();
            {
                int fm = fold_mark();

                if (whale_dbg_env("WHALE_OP_DBG"))
                    fprintf(stderr, "[label] pos=%d depth=%d outlen=%d comma=%d base=%d len=%d tail=%d\n",
                            pos, whale_loop_depth, *whale_out_len, whale_comma_open,
                            whale_comma_base, whale_comma_len,
                            (*whale_out_len > 0) ? whale_out_tok[*whale_out_len - 1] : -1);
                wt_slot("L", pos); wt(':');
                fold_commit(fm);
            }
            /* Int-region exit boxing: the loop is left through pos, so every
               mirror is boxed back once (`L<d> = (double)I<d>`).

               This has to be emitted AFTER the label, not before it. Before,
               the boxing sat between the back edge's `goto Lhead` and the
               `L<exit>:` definition - a position nothing jumps to, so the
               loop left straight past it and every mirrored local kept
               whatever the double held before the loop. `for (; i < n; i++) {}`
               returning `i` answered 0 for every n because of exactly this.

               It fires only at the head test's exit: a body-internal join
               shares targets[] but never equals exitp (recognition refused
               exits inside [head, back]). */
            if (whale_int_ok && pos == whale_int_exit) {
                int dd;

                for (dd = 0; dd < var_count && dd < WHALE_JIT_MAX_SLOTS; dd++) {
                    int bfm;

                    if (!whale_int_mirror[dd])
                        continue;
                    bfm = fold_mark();
                    wt_slot("L", dd); wt('=');
                    wt('('); wk(JS_WK_DOUBLE); wt(')');
                    wt_slot("I", dd); wt(';');
                    fold_commit(bfm);
                }
                whale_int_in = 0;
            }
        }

    /* --- peephole 1: <load> <load> <binop> [put_loc] -> one assignment --- */
    /* A deferred local is not a "load" (whale_load_analyze refuses to read a
       pending expression as L<idx>), so `var v = <expr>; if (v < lo)` resolved
       neither operand and the comparison re-emitted the whole expression
       instead of reading the variable the statement had just stored. Flushing
       first makes both operands real loads - and it is a win on its own, since
       the expression was being computed twice (once for `v`, once for the
       test). minmax's inner loop is exactly this shape, 16M times. */
    if (op == OP_lt || op == OP_lte || op == OP_gt || op == OP_gte ||
        op == OP_eq || op == OP_neq || op == OP_strict_eq ||
        op == OP_strict_neq)
        local_flush_all(var_count);
    ok1 = whale_load_analyze(info, pc, pos, cur, var_count, whale_lo_c, whale_lo_cv, &l1, &t1, &k1, &i1, &cv1);

        if (ok1) {
            p2 = pos + l1;
            if (p2 < len)
                ok2 = whale_load_analyze(info, pc, p2, cur, var_count, whale_lo_c, whale_lo_cv, &l2, &t2, &k2, &i2, &cv2);
        } else if (op == OP_get_loc0_loc1 && var_count >= 2 &&
                   cur[0] != WHALE_T_UNKNOWN && cur[1] != WHALE_T_UNKNOWN &&
                   !whale_loc_read_refused(0, var_count, whale_lo_c) &&
                   !whale_loc_read_refused(1, var_count, whale_lo_c)) {
            k1 = WLD_SLOT; i1 = 0;
            k2 = WLD_SLOT; i2 = 1;
            t1 = cur[0];
            t2 = cur[1];
            l1 = 1;
            l2 = 0;
            p2 = pos + 1;
            ok1 = ok2 = 1;
        }
        if (ok1 && ok2) {
            int p3 = p2 + l2;
            int op3 = (p3 < len) ? pc[p3] : 0;

            {
            int is_cmp = 0;
            int opid = whale_binop_op(op3, &is_cmp);
            int l3 = (opid >= 0) ? whale_op_size_of(op3) : 0;
            int p4 = p3 + l3;
            int dst = -1, l4 = 0;

            if (opid >= 0 && p4 < len && pc[p4] >= OP_put_loc0 && pc[p4] <= OP_put_loc3) {
                dst = pc[p4] - OP_put_loc0;
                l4 = 1;
            } else if (opid >= 0 && p4 < len && pc[p4] == OP_put_loc8) {
                dst = (int)pc[p4 + 1];
                l4 = 2;
            } else if (opid >= 0 && p4 < len && pc[p4] == OP_put_loc) {
                dst = (int)whale_get_u16(pc + p4 + 1);
                l4 = 3;
            }
            /* The fusion replaces the whole span [pos, p4 + l4) with one
               statement and jumps pos past it, so every offset in
               (pos, p4 + l4) stops being visited. A jump into the middle
               loses its label and the unit fails to parse with "label used
               but not defined". The ternary join is the common one:
               `c ? a : b` compiles to `<a>; goto L; <b>; L:` and L can name
               the second operand - `(c ? o : 1) + 2` put L on the `push_2`
               that the constant fold then swallowed. pos itself keeps its
               label (the main loop emitted it before this peephole ran), so
               the span starts at pos + l1. Refusing the fusion is always
               safe: the plain path emits the same instructions one at a
               time. */
            if (opid >= 0 && !whale_fuse_span_clear(targets, pos + l1, p4 + l4)) {
                if (whale_dbg_env("WHALE_OP_DBG"))
                    fprintf(stderr, "[fuse] refuse pos=%d span=[%d,%d)\n",
                            pos, pos + l1, p4 + l4);
                opid = -1;
            }

            if (opid >= 0 && whale_type_is_num(t1) && whale_type_is_num(t2)) {
                /* The whole span below is about to be replaced by one emitted
                   statement, and `pos` jumps to p4 + l4 - so every bytecode
                   offset in [pos, p4 + l4) stops being a position the loop
                   visits. A jump INTO that span therefore loses its landing
                   site: the label is never emitted and the unit fails to
                   compile with `label 'L<n>' used but not defined`.

                   The ternary is the shape that hits it: `c ? a : b` compiles
                   to `<a>; goto L; L2: <b>; L: put_loc`, so the join label L
                   names the put_loc - exactly the instruction this peephole
                   wants to swallow. cf_ternary, cf_while and nest1..3 all
                   fell back to the interpreter on this one rule.

                   Refusing the fusion here is always safe: the plain path
                   emits the same three instructions one at a time. */
                if (l4 > 0 && !whale_fuse_span_clear(targets, pos, p4 + l4)) {
                    dst = -1;
                    l4 = 0;
                }

                /* Algebraic identities that remove the operation entirely, and
                   with it a whole statement: x*1, 1*x, x/1 and x-0 are all just
                   x. Deliberately NOT here: x+0 and 0+x (-0 + 0 is +0, so the
                   sign changes) and x*0 (NaN * 0 is NaN, not 0). */
                {
                    int id_keep = -1;    /* 0 = keep the left operand, 1 = right */

                    if (op3 == OP_mul) {
                        if ((k2 == WLD_INT || k2 == WLD_REAL) && cv2 == 1.0)
                            id_keep = 0;
                        else if ((k1 == WLD_INT || k1 == WLD_REAL) && cv1 == 1.0)
                            id_keep = 1;
                    } else if (op3 == OP_div) {
                        if ((k2 == WLD_INT || k2 == WLD_REAL) && cv2 == 1.0)
                            id_keep = 0;
                    } else if (op3 == OP_sub) {
                        /* x-0 keeps x, including -0 - 0 == -0 */
                        if ((k2 == WLD_INT || k2 == WLD_REAL) && whale_lit_is_pos_zero(cv2))
                            id_keep = 0;
                    }
                    /* Fold two constants as doubles below, even for 1*x.
                       Keeping an int token would turn (1*3)/2 into 1. */
                    if (id_keep >= 0 && !((k1 == WLD_INT || k1 == WLD_REAL) &&
                                         (k2 == WLD_INT || k2 == WLD_REAL))) {
                        int fm = fold_mark();

                        if (dst >= 0) {
                            /* the variable is written here, so any pending
                               expression for it must be dropped first */
                            local_forget(dst);
                            wt_slot("L", dst); wt('=');
                            if (id_keep == 0) whale_load_emit(k1, i1, cv1);
                            else whale_load_emit(k2, i2, cv2);
                            wt(';');
                            fold_commit(fm);
                            cur[dst] = (whale_ty_t)(id_keep == 0 ? t1 : t2);
                        } else {
                            if (id_keep == 0) whale_load_emit(k1, i1, cv1);
                            else whale_load_emit(k2, i2, cv2);
                            /* The result IS the kept operand, so its
                               invariance travels with it. */
                            fold_set(sp, fm, id_keep == 0
                                     ? whale_load_inv(k1, i1)
                                     : whale_load_inv(k2, i2));
                            cur[var_count + sp] = (whale_ty_t)(id_keep == 0 ? t1 : t2);
                            sp += 1;
                        }
                        pos = p4 + l4;
                        continue;
                    }
                }

                if (is_cmp) {
                    if (dst >= 0) {
                        int fm = fold_mark();

                        local_forget(dst);
                        wt_slot("L", dst); wt('='); wt('('); whale_load_emit(k1, i1, cv1); wt_op(opid); whale_load_emit(k2, i2, cv2); wt(')'); wt('?'); wt_int(1); wt(':'); wt_int(0); wt(';');
                        fold_commit(fm);
                        cur[dst] = WHALE_T_BOOL;
                    } else {
                        int btgt = 0, bis_true = 0, bisz = 0;

                        /* Same compare-into-branch as the general path, for the
                           peephole shape: `<load> <load> <cmp>; if` folds to one
                           branch with no boolean temporary. State machine
                           mirrors the unfused push-plus-if (a BOOL slot is
                           recorded and then consumed): only the emitted shape
                           differs. */
                        if (whale_next_is_branch(pc, len, p4 + l4, 0, &btgt, &bis_true, &bisz) &&
                            whale_fuse_span_clear(targets, p4 + l4, p4 + l4 + bisz)) {
                            int fm, cf;

                            local_flush_all(var_count);
                            /* live slots below the fused compare go across the
                               branch: canonical names, see fold_materialize_live */
                            fold_materialize_live(sp, cur, var_count);
                            fm = fold_mark();
                            wt('('); whale_load_emit(k1, i1, cv1); wt_op(opid); whale_load_emit(k2, i2, cv2); wt(')');
                            fold_set(sp, fm, whale_load_inv(k1, i1) && whale_load_inv(k2, i2));
                            cur[var_count + sp] = WHALE_T_BOOL;
                            sp += 1;
                            /* `((cmp) ? a : b)`, not `!(cmp)`: TinyCC folds the
                               negation into the flipped condition code and loses
                               the unordered case, so `!(1.0 < NaN)` comes out 0
                               where C says 1. The ternary keeps whatever the
                               comparison produced. Same fix as the general path
                               below. */
                            cf = fold_mark();
                            wk(JS_WK_IF); wt('(');
                            wt('('); fold_inline(sp - 1); wt(')');
                            wt('?'); wt_int(bis_true ? 1 : 0); wt(':');
                            wt_int(bis_true ? 0 : 1);
                            wt(')'); wk(JS_WK_GOTO); wt_slot("L", btgt); wt(';');
                            fold_commit(cf);
                            sp--;
                            if ((btgt >= 0) && (btgt <= len) && (!seen[btgt])) {
                                cur[state_len - 1] = (whale_ty_t)sp;
                                seen[btgt] = 1;
                                memcpy(snap + (size_t)btgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                            }
                            pos = p4 + l4 + bisz;
                            continue;
                        }
                        {
                            int fm = fold_mark();

                            wt('('); whale_load_emit(k1, i1, cv1); wt_op(opid); whale_load_emit(k2, i2, cv2); wt(')'); wt('?'); wt_int(1); wt(':'); wt_int(0);
                            fold_set(sp, fm, whale_load_inv(k1, i1) && whale_load_inv(k2, i2));
                            cur[var_count + sp] = WHALE_T_BOOL;
                            sp += 1;
                        }
                    }
                } else {
                    /* Constant folding: both sides are literals, so evaluate
                       now and emit the answer. Double arithmetic matches the
                       runtime exactly (same IEEE semantics, including 1/0=Inf
                       and 0/0=NaN), and there is no int-divide trap because the
                       computation stays in doubles. This is what turns
                       loop-invariant `(a+b)` with constant a/b into `4.0`. */
                    if (!is_cmp &&
                        (k1 == WLD_INT || k1 == WLD_REAL) &&
                        (k2 == WLD_INT || k2 == WLD_REAL) &&
                        (opid == JS_OP_ADD || opid == JS_OP_SUB ||
                         opid == JS_OP_MUL || opid == JS_OP_DIV)) {
                        double cvr = (opid == JS_OP_ADD) ? cv1 + cv2
                            : (opid == JS_OP_SUB) ? cv1 - cv2
                            : (opid == JS_OP_MUL) ? cv1 * cv2 : cv1 / cv2;
                        int fm = fold_mark();

                        /* Retain a double even for integral answers. The
                           next op can be division, and int cannot represent
                           -0, infinities or NaN. */
                        if (dst >= 0) {
                            local_forget(dst);
                            wt_slot("L", dst); wt('=');
                            wt_num(cvr);
                            wt(';');
                            fold_commit(fm);
                            cur[dst] = WHALE_T_NUM;
                            if (assign_cnt[dst] == 1) {
                                whale_lo_c[dst] = 1;
                                whale_lo_cv[dst] = cvr;
                            } else {
                                whale_lo_c[dst] = 0;
                            }
                        } else {
                            wt_num(cvr);
                            fold_set(sp, fm, 1);   /* folded literals */
                            cur[var_count + sp] = WHALE_T_NUM;
                            sp += 1;
                        }
                        pos = p4 + l4;
                        continue;
                    }
                    /* inv tracks loop-invariance through the peephole. A SLOT
                       operand whose local the loop body never writes is as
                       constant as a literal - `a` in
                       `for (...) s = (a+b)*...` - so whale_load_inv counts
                       INT/REAL/ARG and unwritten SLOTs alike. */
                    {
                        int inv1 = whale_load_inv(k1, i1);
                        int inv2 = whale_load_inv(k2, i2);

                        if (dst >= 0) {
                            int fm = fold_mark();

                            local_forget(dst);
                            wt_slot("L", dst); wt('='); whale_load_emit(k1, i1, cv1); wt_op(opid); whale_load_emit(k2, i2, cv2); wt(';');
                            fold_commit(fm);
                            cur[dst] = WHALE_T_NUM;
                        } else {
                            int fm = fold_mark();

                            whale_load_emit(k1, i1, cv1); wt_op(opid); whale_load_emit(k2, i2, cv2);
                            fold_set(sp, fm, inv1 && inv2);
                            cur[var_count + sp] = WHALE_T_NUM;
                            sp += 1;
                        }
                    }
                }
                pos = p4 + l4;
                continue;
            }
            }
        }

        /* --- peephole 2: <load> put_loc -> direct copy --- */
        if (ok1 && whale_type_is_num(t1)) {
            int pb = pos + l1;
            int d2 = -1, l5 = 0;

            if (pb < len && pc[pb] >= OP_put_loc0 && pc[pb] <= OP_put_loc3) {
                d2 = pc[pb] - OP_put_loc0;
                l5 = 1;
            } else if (pb < len && pc[pb] == OP_put_loc8) {
                d2 = (int)pc[pb + 1];
                l5 = 2;
            } else if (pb < len && pc[pb] == OP_put_loc) {
                d2 = (int)whale_get_u16(pc + pb + 1);
                l5 = 3;
            }
            /* The store this fold swallows must not be a jump target. `c ? a : b`
               compiles to `<a>; goto L; L2: <b>; L: put_loc`, so the join label
               L names the store - exactly the instruction this peephole steps
               over. Without the check the label was never emitted and the unit
               failed to parse with `label 'L22' used but not defined`, which is
               how a ten-line function with one ternary stayed interpreted.
               Only the skipped span is checked: the load at `pos` still gets its
               own label from the main loop, and the fused statement has the same
               net stack effect, so a jump to the load is unaffected. */
            if (d2 >= 0 && d2 < var_count &&
                !whale_fuse_span_clear(targets, pb, pb + l5)) {
                d2 = -1;
                l5 = 0;
            }
            if (d2 >= 0 && d2 < var_count) {
                /* `L = L` is a leftover worth dropping, not emitting: the
                   QuickJS parser already folds things like `x * 1` into a
                   plain copy, and a store that changes nothing is pure
                   overhead in a loop body. Type bookkeeping below still runs. */
                if (!(k1 == WLD_SLOT && i1 == d2)) {
                    int fm = fold_mark();

                    local_forget(d2);
                    wt_slot("L", d2); wt('='); whale_load_emit(k1, i1, cv1); wt(';');
                    fold_commit(fm);
                }
                cur[d2] = (whale_ty_t)t1;
                /* c1 was never assigned (it stays 0 from its declaration), so
                   this arm never fired and constant initialisers never
                   propagated - every loop re-read them as variables. A load
                   whose kind is a constant IS the constant. */
                if (assign_cnt[d2] == 1 &&
                    (k1 == WLD_INT || k1 == WLD_REAL)) {
                    whale_lo_c[d2] = 1;
                    whale_lo_cv[d2] = cv1;
                } else {
                    whale_lo_c[d2] = 0;
                }
                pos = pb + l5;
                continue;
            }
        }

        /* Control flow is about to leave this position, and a pending local
           expression is not yet stored anywhere at run time: it would only be
           written where the value is next read, which the jump skips over. So
           every deferred local has to be in its variable before the jump. This
           is what a loop back edge needs - without it the loop counter is never
           updated and the loop does not terminate. */
        if (op == OP_goto || op == OP_goto8 || op == OP_goto16 ||
            op == OP_if_false || op == OP_if_false8 ||
            op == OP_if_true || op == OP_if_true8 ||
            op == OP_gosub || op == OP_ret)
            local_flush_all(var_count);

        /* Every handler indexes cur[var_count + sp - k] for as many operands as
           its opcode pops, so an `sp` below that is an out-of-bounds write, not
           a wrong answer: fold_materialize(-1) writes before whale_vexpr[] and
           the process dies later inside the allocator (0xC0000374). The
           generator has to keep `sp` in step with the engine's stack at every
           instruction; when it does not - as it did not after the fclosure
           elision above skipped two opcodes - refusing the function is correct
           and cheap, and the alternative is heap corruption. This is the one
           place that sees every instruction, so the check lives here and not in
           each of the hundred-odd handlers.

           It has to sit after the jump-target restore above, not before it:
           `sp` at a target comes from the edges that reach it, and the value the
           linear scan happened to leave is meaningless there. Checked earlier,
           this reported underflow at the first `put_loc` of a catch handler -
           the dead code between the `goto` and the handler had dropped the
           stack to 0. */
        {
            int n_pop = 0, n_push = 0;

            JS_WhaleOpArityAt(pc, len, pos, &n_pop, &n_push);
            if (n_pop > sp) {
                if (getenv("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[bail] pos=%d op=%d (%s) stack underflow "
                            "sp=%d np=%d\n", pos, op, whale_op_name(op), sp, n_pop);
                whale_out_line = __LINE__;
                goto out;
            }
        }

        /* Reclaim object slots no live value names.

           whale_objs was a monotonic cursor: every object literal, parked call
           result, closure cell and `this` took a slot and nothing but a `drop`
           ever gave one back, and then only if it happened to be the highest.
           A top-level script - `console.log(...)` a few times, a function
           literal, a string constant per call site - therefore exhausted the
           15 encodable slots before its body ended and the whole <eval> fell
           back to the interpreter, which is exactly the shape every perftest
           driver has.

           The correct question is not "how many were ever handed out" but "how
           many can a live value still name". A slot is live if some local or
           stack entry still carries it; the locals are always live (their type
           is the slot for the rest of the function), so only the stack can
           release one, and only at the top of the range: lowering the cursor to
           the highest still-referenced slot + 1 keeps every earlier allocation
           valid and needs no free list, no bitmap and no snapshot handling.

           `whale_objs` can therefore fall as well as rise, so anything that
           compared it against a saved value has to look at whale_gen_objs
           (the high-water mark published at the end) instead. */
        {
            int hi = 0, q;

            for (q = 0; q < var_count; q++)
                if (WHALE_IS_OBJLIKE(cur[q]) && WHALE_SLOT(cur[q]) + 1 > hi)
                    hi = WHALE_SLOT(cur[q]) + 1;
            /* A local that has ever held a slot keeps it for the rest of the
               function: loc_slot[] is never cleared, and a later assignment
               writes back into it. Missing this let the cursor fall below a
               slot the local still owns, so a fresh allocation could take that
               number and the two values would overwrite each other. */
            for (q = 0; q < var_count; q++)
                if (loc_slot[q] >= 0 && loc_slot[q] + 1 > hi)
                    hi = loc_slot[q] + 1;
            for (q = 0; q < sp; q++)
                if (WHALE_IS_OBJLIKE(cur[var_count + q]) &&
                    WHALE_SLOT(cur[var_count + q]) + 1 > hi)
                    hi = WHALE_SLOT(cur[var_count + q]) + 1;
            for (q = 0; q < WHALE_VR_MAX; q++)
                if (whale_vr_slot[q] >= 0 && whale_vr_slot[q] + 1 > hi)
                    hi = whale_vr_slot[q] + 1;
            for (q = 0; q < arg_count; q++)
                if (arg_obj_slot[q] >= 0 && arg_obj_slot[q] + 1 > hi)
                    hi = arg_obj_slot[q] + 1;
            for (q = 0; q < whale_pool_next; q++)
                if (whale_str_vslot[q] >= 0 && whale_str_vslot[q] + 1 > hi)
                    hi = whale_str_vslot[q] + 1;
            if (whale_str_obj_slot >= 0 && whale_str_obj_slot + 1 > hi)
                hi = whale_str_obj_slot + 1;
            /* A catch slot holds the exception the handler will read, so it has
               to survive the whole try body. It is named by whale_handlers[]
               and by nothing in cur[], so without this the cursor could fall
               below it and a fresh allocation would take the same number - the
               throw path would then park the exception into a slot another
               value is using. */
            for (q = 0; q < whale_catch_depth; q++)
                if (whale_handlers[q].slot + 1 > hi)
                    hi = whale_handlers[q].slot + 1;
            if (whale_objs > whale_objs_hi)
                whale_objs_hi = whale_objs;
            if (whale_objs > hi)
                whale_objs = hi;
        }

        switch (op) {
        case OP_push_minus1:
        case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
        case OP_push_4: case OP_push_5: case OP_push_6: case OP_push_7:
            {
                int fm = fold_mark();

                wt_int(op == OP_push_minus1 ? -1 : op - OP_push_0);
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
            }
            break;
        case OP_push_i8:
            {
                int fm = fold_mark();

                wt_int((int)(int8_t)pc[pos + 1]);
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
            }
            break;
        case OP_push_i16:
            {
                int fm = fold_mark();

                wt_int((int)(int16_t)whale_get_u16(pc + pos + 1));
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
            }
            break;
        case OP_push_i32:
            {
                int fm = fold_mark();

                wt_int((int)(int32_t)whale_get_u32(pc + pos + 1));
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
            }
            break;
        case OP_fclosure:
        case OP_fclosure8:
            /* The JIT keeps locals in scalars or parked slots. A child
               capturing this frame needs the interpreter's live cells.
               Replaying the try body when the pool lookup fails would
               repeat calls (including iterator.next) already committed. */
            if (whale_catch_depth > 0 && info->var_ref_count > 0)
                { whale_out_line = __LINE__; goto out; }
            /* A function *declaration* is `push_const M; fclosure; put_locN`,
               and the pre-scan recorded which pool entry that local ends up
               holding - so the whole sequence can be elided, because a later
               call through the local expands the closure in place.

               A closure in any other position is a value, and emitting nothing
               for it leaves garbage where the caller reads a result. The
               common shape is `return function () {...}`: `fclosure; return`,
               no store at all. That was silently miscompiled - the function
               compiled "successfully" and returned a broken value, which is
               the worst failure mode there is (WhaleNode hit it as a bare
               `TypeError: not a function` from a decorator factory that had
               gone hot). Only the declaration shape may be elided. */
            {
                int npos = pos + sz;
                int s4 = (npos < len) ? whale_op_size_of(pc[npos]) : 0;
                int ln;

                /* A function *expression* assigned to a variable carries a
                   `set_name` between the closure and the store (the name comes
                   from the assignment target). It is cosmetic, and the store it
                   precedes is still the one this closure lands in - so step over
                   it here, exactly as the pre-scan does. */
                if (s4 > 0 && pc[npos] == OP_set_name) {
                    npos += s4;
                    s4 = (npos < len) ? whale_op_size_of(pc[npos]) : 0;
                }
                ln = (s4 > 0) ? whale_store_local(pc, len, npos, s4) : -1;

                /* The declaration shape: the store that follows is part of the
                   declaration, and both are elided - the local's own recorded
                   callee stands in for the closure. Only when the pre-scan
                   recorded one: it records only a local whose every read is a
                   call target, and a declaration that is also used as a value
                   has to build the closure like any other. */
                if (ln >= 0 && whale_loc_fn[ln] >= 0) {
                    /* The store is skipped, not emitted - so it must not be a jump
                       target, or its label disappears and the unit fails to parse
                       with "label used but not defined". Same rule as the fused
                       compare+branch (see whale_fuse_span_clear). */
                    if (!whale_fuse_span_clear(targets, npos, npos + s4))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    /* The loop tail adds this instruction's own size, so the new
                       position is the store's end minus one instruction size. It
                       used to be `pos = npos + s4`, which lands on the opcode right
                       after the store and then advances *again*: two opcodes were
                       skipped and the whole stack state after the declaration was
                       wrong. Against `var __m = {};` the skipped `object`/`set_loc0`
                       left the object off the stack, so the next `swap` ran with
                       sp=1 and fold_materialize(-1) wrote before whale_vexpr[] -
                       the heap corruption behind 0xC0000374. */
                    pos = npos + s4 - sz;
                    /* The store that would have set this local's type is skipped,
                       so the elision has to set it - otherwise every read of a
                       declared function sees WHALE_T_UNKNOWN and the whole function
                       bails. That masked itself behind the crash above for as long
                       as the crash existed. WHALE_T_FN is the type get_loc already
                       knows how to hand to a call site, and it is not numeric, so
                       nothing else will consume it by accident. */
                    if (ln < var_count)
                        cur[ln] = WHALE_T_FN;
                    break;
                }

                /* Anything else is a closure *value*: `var g = function (v) {}`
                   in a loop, `return function () {}`, an IIFE's callee. It is a
                   real object with its own captured-variable cells, so the
                   engine builds it behind a helper and it travels as a parked
                   value - into a local, a call argument, a return. Refusing it
                   took the whole function down, and defining a callback per
                   iteration is the ordinary front-end shape (React's render
                   callbacks, every `arr.map(function (x) {})`).

                   The pool index is recovered the same way the pre-scan does it:
                   fclosure8 carries it inline, the 5-byte form follows a
                   push_const. */
                {
                    int idx = (op == OP_fclosure8)
                                  ? (int)pc[pos + 1]
                                  : ((pos >= 5 && pc[pos - 5] == OP_push_const)
                                         ? (int)whale_get_u32(pc + pos - 5 + 1) : -1);
                    int os;

                    if (idx < 0 || idx >= info->cpool_count)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    os = whale_objs++;
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCpoolClosure");
                        wt('('); wt_id("ctx"); wt(','); wt_int(idx); wt(',');
                        wt_int(os); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    cur[var_count + sp] = WHALE_VAL_T(os);
                    sp++;
                }
            }
            break;

        /* The name a function expression is given: `var g = function () {}` is
           fclosure; set_name "g"; put_locN, and the closure sits on top of the
           stack. The name is cosmetic - it only shows up in stack traces and
           Function.name - so this is an in-place property write on the parked
           value and nothing travels back to the stack. */
        case OP_set_name:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int ta = cur[var_count + sp - 1];

                if (!WHALE_IS_SLOT(ta))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int fm = fold_mark();

                    wt_id("JS_WhaleObjSetName"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(WHALE_SLOT(ta)); wt(','); wt_int(atom); wt(')'); wt(';');
                    fold_commit(fm);
                }
            }
            break;

        case OP_push_const:
        case OP_push_const8:
            {
                int idx = (op == OP_push_const8) ? (int)pc[pos + 1] : (int)whale_get_u32(pc + pos + 1);
                JSValue c;
                int ct, fm;

                if (idx < 0 || idx >= info->cpool_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                c = info->cpool[idx];
                ct = JS_VALUE_GET_TAG(c);
                if (ct != JS_TAG_INT && !JS_TAG_IS_FLOAT64(ct)) {
                    /* Every other tag - a class's function bytecode (a
                       `push_const8 ctor; define_class` entry, which is a
                       pointer and not a callable object), a string, a bigint,
                       an object - has no double to fold, so it is parked in an
                       object slot as an opaque value and the consumer decides
                       what to do with it. Refusing here is what kept every
                       function that mentions a string constant interpreted. */
                    int os;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    os = whale_objs++;
                    {
                        int fm2 = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCpoolValue");
                        wt('('); wt_id("ctx"); wt(','); wt_int(idx); wt(',');
                        wt_int(os); wt(')'); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm2);
                    }
                    cur[var_count + sp] = WHALE_VAL_T(os);
                    sp++;
                    break;
                }
                fm = fold_mark();
                if (ct == JS_TAG_INT)
                    wt_int((int)JS_VALUE_GET_INT(c));
                else
                    wt_num(JS_VALUE_GET_FLOAT64(c));
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_NUM;
                sp++;
            }
            break;
        case OP_push_true:
            {
                int fm = fold_mark();

                wt_int(1);
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_BOOL;
                sp++;
            }
            break;
        case OP_push_false:
            {
                int fm = fold_mark();

                wt_int(0);
                fold_set(sp, fm, 1);
                cur[var_count + sp] = WHALE_T_BOOL;
                sp++;
            }
            break;

        /* Property-key conversion. The JIT only holds numbers, so a value here is
           already its own property key and this is the identity. Checked rather
           than assumed: a non-number would mean something else got this far and
           must deopt. */
        case OP_to_propkey:
        case OP_to_propkey2:
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            break;

        /* Is the value null / undefined?

           This used to be a constant 0, on the theory that nothing the
           generator can hold is ever nil - the operand types at the time were
           numbers, booleans, functions and objects. That stopped being true when
           null, undefined and the catch-slot undefined started travelling as
           parked values (WHALE_T_VAL), and folding those to "never nil" answers
           wrongly. A parked value is asked at run time; every other type still
           folds, because for those the answer really is a compile-time fact. */
        case OP_is_undefined_or_null:
        case OP_is_undefined:
        case OP_is_null:
            {
                int tb = cur[var_count + sp - 1];
                int mode = (op == OP_is_undefined) ? 1
                         : (op == OP_is_null) ? 2 : 0;
                int fm;

                if (WHALE_IS_VAL(tb)) {
                    fm = fold_mark();
                    wt_id("JS_WhaleObjSlotIsNil"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(WHALE_VAL_SLOT(tb)); wt(','); wt_int(mode); wt(')');
                    fold_set(sp - 1, fm, 0);   /* a memory read */
                    cur[var_count + sp - 1] = WHALE_T_BOOL;
                    break;
                }
                if (whale_type_is_num(tb) || tb == WHALE_T_BOOL ||
                    tb == WHALE_T_SELF || tb == WHALE_T_FN ||
                    WHALE_IS_VRFN(tb) || WHALE_IS_OBJLIKE(tb)) {
                    fm = fold_mark();
                    wt_int(0);
                    fold_set(sp - 1, fm, 1);
                    cur[var_count + sp - 1] = WHALE_T_BOOL;
                    break;
                }
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            }
            break;

        /* typeof x.

           The second most common bail in the second WhaleNode report (22 of
           157) and the costliest per occurrence: one capability probe -
           `typeof x === "function"` - sent the whole function to the
           interpreter, measured at 12x slower.

           The result is a *string*, and the generator's operand stack holds
           numbers and object slots, so the answer is parked in a slot. For
           every kind the generator knows at compile time the string is a
           compile-time fact, so one helper call writes a literal; only a
           parked JSValue (WHALE_T_VAL) needs the value inspected at run time.

           The atom is chosen by the helper rather than interned here because
           the generator has no atom table of its own - the four names it can
           ever produce are `number`, `boolean`, `function` and `object`, and
           all four are interned already. */
        case OP_typeof:
            {
                int ta = cur[var_count + sp - 1];
                int kind = -1;

                /* WHALE_T_VAL is inside WHALE_IS_OBJLIKE, so the object arm below
                   would swallow it and answer "object" for every string, boolean
                   or undefined that travelled as a parked value. The parked-value
                   arm has to come first - it is the only one that asks the
                   engine. */
                if (WHALE_IS_VAL(ta)) {
                    /* a parked value: let the engine inspect it */
                    int os;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    os = whale_objs++;
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleTypeofValue");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_VAL_SLOT(ta)); wt(',');
                        wt_int(os); wt(')'); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    cur[var_count + sp - 1] = WHALE_VAL_T(os);
                    break;
                }
                if (whale_type_is_num(ta) || ta == WHALE_T_I32 || ta == WHALE_T_IBIT)
                    kind = 0;                       /* "number" */
                else if (ta == WHALE_T_BOOL)
                    kind = 1;                       /* "boolean" */
                else if (ta == WHALE_T_SELF || ta == WHALE_T_FN || WHALE_IS_VRFN(ta))
                    kind = 2;                       /* "function" */
                else if (WHALE_IS_OBJLIKE(ta) || WHALE_IS_ARR(ta))
                    kind = 3;                       /* "object" */
                if (kind < 0)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int os;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    os = whale_objs++;
                    {
                        int fm = fold_mark();

                        /* JS_WhaleObjSlotAtom with a compile-time atom would
                           need atom interning here; this helper picks the
                           atom from the kind instead. */
                        wt_id("JS_WhaleTypeofKind"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(kind); wt(','); wt_int(os); wt(')'); wt(';');
                        fold_commit(fm);
                    }
                    cur[var_count + sp - 1] = WHALE_VAL_T(os);
                }
            }
            break;

        /* typeof x === "function" / === undefined, as one opcode. Same folding
           as OP_typeof, but the answer is a boolean the branch can consume, so
           a known kind short-circuits to 0 or 1 without any string. */
        case OP_typeof_is_function:
        case OP_typeof_is_undefined:
            {
                int ta = cur[var_count + sp - 1];
                int is_fn = (op == OP_typeof_is_function);
                int known = -1;         /* 0 = false, 1 = true */

                /* Same trap as OP_typeof: WHALE_T_VAL is inside
                   WHALE_IS_OBJLIKE, so the object arm used to answer a
                   compile-time `false` for a function that travelled as a parked
                   value. Ask the engine instead. */
                if (WHALE_IS_VAL(ta)) {
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                }
                if (whale_type_is_num(ta) || ta == WHALE_T_I32 || ta == WHALE_T_IBIT)
                    known = is_fn ? 0 : 0;
                else if (ta == WHALE_T_BOOL)
                    known = 0;
                else if (ta == WHALE_T_SELF || ta == WHALE_T_FN || WHALE_IS_VRFN(ta))
                    known = is_fn ? 1 : 0;
                else if (WHALE_IS_OBJLIKE(ta) || WHALE_IS_ARR(ta))
                    known = 0;
                if (known < 0)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int fm = fold_mark();

                    /* fold_set, not fold_commit: the answer is a *value* the next
                       instruction may inline, and committing it would publish the
                       bare literal as a statement of its own. That is what
                       produced `L14 : 0 return ( A0 ) ;` - the `0` was this
                       fold's commit, and the `return` then inlined whatever
                       expression the slot still held from before (the argument),
                       so `typeof x === "function"` came out as `x`. Every other
                       folding arm here uses fold_set for exactly this reason. */
                    wt_int(known);
                    fold_set(sp - 1, fm, 1);
                    cur[var_count + sp - 1] = WHALE_T_BOOL;
                }
            }
            break;

        /* Exchange the top two values. Materialising both first reduces this to
           a swap of the two stack slots' bookkeeping - including the object slot
           number, which rides in the type byte, so it needs nothing extra.

           Only a slot with a pending expression needs materialising, and only a
           numeric one has an expression at all: an object/array/parked value
           names its slot in the type byte and its fold buffer is deliberately
           empty, so calling fold_materialize on it emitted `_wsv[n] = ( ) ;` -
           which TinyCC rejects with "identifier expected" and which took the
           whole function down. `{}` followed by `swap` is not exotic: it is what
           every `obj[key] = v` compiles to (the parser pushes the container, a
           key and a value, then swaps them into place). */
        case OP_swap:
            {
                int a = sp - 2, b = sp - 1;
                WhaleVExpr ve;
                whale_ty_t tb;
                int tn;

                if (!WHALE_IS_SLOT(cur[var_count + a]) &&
                    !WHALE_IS_STRUCT(cur[var_count + a]))
                    fold_materialize(a);
                if (!WHALE_IS_SLOT(cur[var_count + b]) &&
                    !WHALE_IS_STRUCT(cur[var_count + b]))
                    fold_materialize(b);
                ve = whale_vexpr[a]; whale_vexpr[a] = whale_vexpr[b]; whale_vexpr[b] = ve;
                tb = whale_vmat[a];  whale_vmat[a]  = whale_vmat[b];  whale_vmat[b]  = tb;
                tn = whale_vname[a]; whale_vname[a] = whale_vname[b]; whale_vname[b] = tn;
                tb = cur[var_count + a];
                cur[var_count + a] = cur[var_count + b];
                cur[var_count + b] = tb;
            }
            break;

        /* `new F(...)`. Stack is [func, new.target, args...].

           `new Uint8Array(n)` has its own lowering. Everything else goes through the
           engine's constructor path: `new` does the whole prototype dance, and one
           call out is the honest price for keeping the function compiling at all -
           a single `throw new Error(...)` used to drop it back to the interpreter,
           because this opcode was refused and the refusal was global. */
        case OP_call_constructor:
            {
                int argc = (int)whale_get_u16(pc + pos + 1);
                int fslot = sp - argc - 2;
                int tc;

                if (fslot < 0 || argc < 0 || argc > WHALE_CALL_SLOTS)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                tc = cur[var_count + fslot];
                if (argc == 1 && WHALE_IS_OBJ(tc) &&
                    whale_type_is_num(cur[var_count + sp - 1])) {
                    /* new.target is deliberately not checked: for `new Uint8Array(n)`
                       the bytecode passes the constructor itself as the target, and a
                       target that is some other function cannot change what this
                       construction makes. */
                    int out = whale_objs++;

                    if (out >= WHALE_OBJ_SLOTS)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!');
                        wt_id("JS_WhaleNewU8Array"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_OBJ_SLOT(tc)); wt(',');
                        fold_inline(sp - 1); wt(','); wt_int(out); wt(')');
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    sp = fslot;
                    cur[var_count + sp] = WHALE_OBJ_T(out);
                    sp++;
                    break;
                }
                {
                    int cc = -1, ret_slot, k, fm, nxt = pos + sz;

                    /* The callee has to be reachable through a slot: the helper looks
                       it up there. A function this compilation can see is parked from
                       the constant pool; anything else must already be parked. */
                    if (whale_dbg_env("WHALE_JIT_DUMP"))
                        fprintf(stderr, "[ctor] pos=%d argc=%d tc=%d fslot=%d sp=%d\n",
                                pos, argc, tc, fslot, sp);
                    if (WHALE_IS_VAL(tc) || WHALE_IS_OBJ(tc))
                        cc = WHALE_IS_VAL(tc) ? WHALE_VAL_SLOT(tc) : WHALE_OBJ_SLOT(tc);
                    else if (tc != WHALE_T_FN && tc != WHALE_T_SELF)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];

                        if (!whale_type_is_num(tk) && !WHALE_IS_VAL(tk) && !WHALE_IS_OBJ(tk))
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    }
                    /* Same rule as a general call: the result is either dead or it is
                       parked as an opaque value. A number would deopt later, and that
                       would run the constructor - and its side effects - twice. */
                    if (nxt < len && (int)pc[nxt] == OP_drop) {
                        ret_slot = -1;
                    } else {
                        if (whale_objs >= WHALE_CALL_BASE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        ret_slot = whale_objs++;
                    }
                    fm = fold_mark();
                    if (cc < 0 && tc != WHALE_T_SELF) {
                        if (whale_objs >= WHALE_CALL_BASE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        cc = whale_objs++;
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCpoolSlot"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(whale_slot_fn[fslot]); wt(',');
                        wt_int(cc); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    }
                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];

                        wk(JS_WK_IF); wt('('); wt('!');
                        if (whale_type_is_num(tk)) {
                            if (tk == WHALE_T_BOOL) {
                                wt_id("JS_WhaleObjSlotBool"); wt('('); wt_id("ctx"); wt(',');
                                wt_int(WHALE_CALL_BASE + k); wt(','); wt('('); wk(JS_WK_INT); wt(')');
                                wt('('); fold_inline(sp - argc + k); wt(')'); wt(')');
                            } else {
                                wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');
                                wt_int(WHALE_CALL_BASE + k); wt(',');
                                fold_inline(sp - argc + k); wt(')');
                            }
                        } else {
                            wt_id("JS_WhaleObjSlotCopy"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(WHALE_IS_VAL(tk) ? WHALE_VAL_SLOT(tk) : WHALE_OBJ_SLOT(tk)); wt(',');
                            wt_int(WHALE_CALL_BASE + k); wt(')');
                        }
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    }
                    wk(JS_WK_IF); wt('('); wt('!');
                    if (tc == WHALE_T_SELF) {
                        /* WHALE_T_SELF is not a slot: the helper takes the
                           constructor from the running frame. `class C {...};
                           new C()` in one script is this shape. */
                        wt_id("JS_WhaleConstructSelfValue"); wt('('); wt_id("ctx"); wt(',');
                    } else {
                        wt_id("JS_WhaleConstructValue"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(cc); wt(',');
                    }
                    wt_int(argc); wt(',');
                    wt_int(WHALE_CALL_BASE); wt(','); wt_int(ret_slot); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    sp = fslot;
                    cur[var_count + sp] = (ret_slot < 0)
                        ? (uint8_t)WHALE_T_UNKNOWN : WHALE_VAL_T(ret_slot);
                    sp++;
                }
            }
            break;

        /* arr[idx] on a typed array. The array is a slot number, so only the
           index needs a value. */
        case OP_get_array_el:
            {
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];
                int os, nm, tk;

                /* What makes either branch below refuse - an index that is not a
                   number, or a container this generator does not know - becomes
                   one instruction handed to the engine.

                   A parked value (WHALE_T_VAL) is refused here: the typed-array
                   arm hands the slot straight to JS_WhaleTAU8Ptr, and a string
                   read as `s[i]` made that helper dereference a JSValue's payload
                   as a byte buffer. A typed-array local keeps WHALE_T_OBJ through
                   put_loc (see the note there), so `flags[k]` on a Uint8Array is
                   still lowered inline. */
                if ((!whale_type_is_num(tb) ||
                     (!WHALE_IS_ARR(ta) && !WHALE_IS_OBJ(ta))) &&
                    whale_step_emit(OP_get_array_el, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                /* A packed array: the elements are JSValue, so the value is read
                   inline exactly as an object field is. */
                if (WHALE_IS_ARR(ta)) {
                    /* `points[i].x` - the element is only ever the receiver of a
                       field read and never a number. Reading it as one deopts on
                       the first object element, and a deopt retires the whole
                       function, so an array of objects stayed on the interpreter
                       for good. The criterion is what makes parking it sound:
                       anything that would use the value as a number refuses. */
                    if (whale_type_is_num(tb) && whale_objs < WHALE_CALL_BASE &&
                        whale_feeds_obj_element(pc, len, pos, sz)) {
                        int vs = whale_objs++;

                        {
                            int fm = fold_mark();

                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrGetVal"); wt('(');
                            wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                            fold_inline(sp - 1); wt(','); wt_int(vs); wt(')'); wt(')'); wt('{');
                            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(fm);
                        }
                        /* The slot names a different element every iteration, and
                           the field cache's steady state keys on the slot alone -
                           it would answer the first element's field for ever
                           (measured: 28 then 0 for a loop over {x:k}). Dirtying
                           the loop's shape proof keeps the shape check on every
                           later read of a VAL, which is what notices the swap. */
                        whale_loop_shape_dirty = 1;
                        cur[var_count + sp - 2] = WHALE_VAL_T(vs);
                        sp--;
                        break;
                    }
                    if (!whale_type_is_num(tb))
                        { whale_out_line = __LINE__; goto out; }
                    os = WHALE_OBJ_SLOT(ta);
                    nm = whale_vserial++;      /* result */
                    tk = whale_vserial++;      /* the index, evaluated once */
                    {
                        int fm = fold_mark();

                        /* resolve the backing store once; a scan does not move it */
                        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ai", os); wt(')'); wt('{');
                        wt_arr("ap", os); wt('='); wt_id("JS_WhaleArrPtr"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("an", os); wt(')'); wt(';');
                        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ap", os); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        wt_arr("ai", os); wt('='); wt_int(1); wt(';');
                        wt('}');
                        /* the index, evaluated once and range-checked */
                        wt_arr("v", tk); wt('='); fold_inline(sp - 1); wt(';');
                        wk(JS_WK_IF); wt('('); wt_arr("v", tk); wt_op(JS_OP_LT); wt_int(0); wt_op(JS_OP_OR);
                        wt('('); wt_arr("v", tk); wt_op(JS_OP_GE); wt_arr("an", os); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        /* int32 or float64 inline; anything else hands off */
                        wt_arr("v", nm); wt('=');
                        wt('('); wt_arr("ap", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_arr("v", tk); wt(']');
                        /* `ap[os][i]` is a JSValue - a value, not a pointer - so
                           member access is `.`. Spelling it `->` is what TinyCC
                           reports as "pointer expected", and it stopped every
                           function that read an array element as a number from
                           compiling at all. */
                        wt_op(JS_OP_DOT); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(8); wt(')');
                        wt('?'); wt_arr("ap", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_arr("v", tk); wt(']');
                        wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64");
                        wt(':'); wt('('); wt_arr("ap", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_arr("v", tk); wt(']');
                        wt_op(JS_OP_DOT); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(0); wt(')');
                        wt('?'); wt('('); wk(JS_WK_DOUBLE); wt(')'); wt_arr("ap", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_arr("v", tk); wt(']');
                        wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT); wt_id("int32");
                        wt(':'); wt_id("JS_WhaleObjValueNum"); wt('('); wt_id("ctx"); wt(',');
                        wt('&'); wt_arr("ap", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_arr("v", tk); wt(']'); wt(','); wt_id("deopt"); wt(')');
                        wt(';');
                        /* The cold arm above DEOPTS for an element that is not a
                           number (it sets *deopt and answers 0). Nothing may
                           consume that 0: the whole point of the flag is that
                           this call re-runs in the interpreter. The field path
                           above has the same check for the same reason. */
                        wk(JS_WK_IF); wt('('); wt('*'); wt_id("deopt"); wt(')'); wk(JS_WK_RETURN); wt_int(0); wt(';');
                        fold_commit(fm);
                        whale_vname[sp - 2] = nm;
                        whale_vmat[sp - 2] = 1;
                        whale_vexpr[sp - 2].inv = 0;   /* a memory read */
                    }
                    cur[var_count + sp - 2] = WHALE_T_NUM;
                    sp--;
                    break;
                }
                if (!WHALE_IS_SLOT(ta) || !whale_type_is_num(tb))
                    { whale_out_line = __LINE__; goto out; }
                os = WHALE_SLOT(ta);
                nm = whale_vserial++;      /* result */
                tk = whale_vserial++;      /* the index, evaluated once */
                {
                    int fm = fold_mark();

                    /* Fetch the buffer once per run, then index it directly. A
                       call per element costs more than the interpreter. */
                    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("oi", os); wt(')'); wt('{');
                    wt_arr("op", os); wt('='); wt('('); wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt(')');
                    wt_id("JS_WhaleTAU8Ptr"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("on", os); wt(')'); wt(';');
                    wt_arr("oi", os); wt('='); wt_int(1); wt(';'); wt('}');
                    wk(JS_WK_DOUBLE); wt_slot("_t", tk); wt('='); fold_inline(sp - 1); wt(';');
                    wk(JS_WK_IF); wt('('); wt('('); wt('!'); wt_arr("op", os); wt(')'); wt_op(JS_OP_OR);
                    wt('('); wt_slot("_t", tk); wt_op(JS_OP_LT); wt_int(0); wt(')'); wt_op(JS_OP_OR);
                    wt('('); wt_slot("_t", tk); wt_op(JS_OP_GE); wt_arr("on", os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
                    wt_arr("op", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_slot("_t", tk); wt(']'); wt(';');
                    fold_commit(fm);
                    whale_vname[sp - 2] = nm;
                    whale_vmat[sp - 2] = 1;
                    whale_vexpr[sp - 2].inv = 0;   /* a memory read */
                }
                cur[var_count + sp - 2] = WHALE_T_NUM;
                sp--;
            }
            break;

        /* `arr[i]` with the container left on the stack: `get_array_el2` pushes the
           value UNDER nothing - it keeps the container and replaces the index
           with the element, so the next opcode can be `call_method` on it. That
           is the `PHASES[p](x)` / `methods[name](...)` dispatch shape.

           The element is opaque - an object, a string, a function - so it cannot
           become a double here; it is parked in a slot and the container stays
           whatever it was. `whale_objs` is what has to be available, and the
           reclaim pass above makes that the common case rather than the wall it
           used to be. */
        case OP_get_array_el2:
            {
                int ca = cur[var_count + sp - 2];
                int cb = cur[var_count + sp - 1];
                int os;

                if (!WHALE_IS_SLOT(ca) || !whale_type_is_num(cb))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrGetVal"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ca)); wt(',');
                    fold_inline(sp - 1); wt(','); wt_int(os); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp - 1] = WHALE_VAL_T(os);
            }
            break;

        /* --- object literals and their fields ---------------------------------
           Only a local object literal is handled, and only field access on it.
           A helper call per access would lose to the interpreter, so the
           helpers take a cache pair the generated code owns: they compare the
           object's shape and, when it is unchanged, go straight to the value.
           Anything unexpected (missing field, accessor, a value that is not a
           number) deopts. */
        case OP_object:
            {
                int os;
                int mono;

                /* Was every field access site in this function observed holding a
                   narrow-enough shape set? If so, the objects built here have a
                   settled layout and can be laid out as a struct. Frequency, not
                   unanimity: mildly polymorphic sites still lay out, their rare
                   fields falling back to the dynamic map.

                   Asked at the function level because per-object would need a
                   provenance array kept in step with cur[] and snapshotted at every
                   jump target. Both cases with a measurement behind them build
                   exactly one object, so this covers them; a function with two
                   objects of different shapes is refused, which is the conservative
                   direction.

                   The reservation rule applies inside: the layout is the union of the
                   observed shapes, so a field only some of them carry still gets a
                   slot, because reserving eight bytes beats falling back. */
                /* generic mode never lays out (forces generic objects, whose
                   field access is all resolve). */
                mono = whale_generic_mode ? 0
                    : whale_sites_freq(whale_field_sites, whale_field_sites_n);
                if (whale_dbg_env("WHALE_PROF_DBG"))
                    fprintf(stderr, "[obj] pos=%d sites=%d mono=%d\n",
                            pos, whale_field_sites_n, mono);

                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                /* A settled layout: hold the object as a C struct in the frame
                   instead of a heap object with a shape, and let the four field
                   access ops read and write its columns directly - one access, no
                   shape check, no pointer chase, no tag branch.

                   On by default. An earlier revision had this off and recorded it
                   as "19x slower than node"; that measurement was wrong. The struct
                   was being created while the accesses still went through
                   JS_WhaleObjFieldPtr, and on top of that a struct-typed local was
                   still being materialised into a C variable - which emitted
                   `L0 = ( )` and made the function fail to compile entirely, so the
                   timing was the interpreter, not the struct. With both halves
                   right:

                       WHALE_NO_UNBOX=1   object 7ms   objshape 823ms
                       default            object 4ms   objshape 563ms
                       stock qjs          object 386ms objshape 1241ms */
                /* A function that hands an object back builds a real one: a
                   JS_CLASS_WHALE_STRUCT with its own columns. It leaves this compilation
                   and the next one meets it as it is - nothing is materialised on the way
                   out or rebuilt on the way in. A function that keeps its object to
                   itself stays on the frame-column path below, which allocates nothing
                   and is already fast. */
                if (!whale_dbg_env("WHALE_NO_UNBOX") && whale_str_n == 0 &&
                    whale_ret_obj_g) {
                    /* The layout: the literal's own define_field names when the
                       profiler saw no access sites (a factory body has none),
                       otherwise the union the sites observed. */
                    int fn = whale_def_atoms_n > 0
                        ? whale_def_atoms_n
                        : whale_layout_from_sites(whale_field_sites,
                                                  whale_field_sites_n,
                                                  whale_str_atoms,
                                                  WHALE_ATOM_MAX,
                                                  info->prefer_gcc ? 0 : 40);

                    if (fn > 0) {
                        int k;

                        if (whale_def_atoms_n > 0)
                            for (k = 0; k < fn; k++)
                                whale_str_atoms[k] = whale_def_atoms[k];
                        {
                            int k, wfm = fold_mark();

                        /* The offset map has to be named before it is built, and
                           these four statements have to be *committed*: the emitters
                           push into the fold sink, and only fold_commit() moves a
                           range into the output. Taking the mark after them (as this
                           did) left them in the sink for good - the generated code
                           built its offset map from `_ws.wa` while `_ws.wa` was
                           still all zeros, so every field lookup by column failed
                           and every field read came back 0. `setField` in
                           immutable_update answered 0 for exactly that. */
                        for (k = 0; k < fn; k++) {
                            wt_arr("wa", k); wt('='); wt_int(whale_str_atoms[k]); wt(';');
                        }
                        fold_commit(wfm);
                        {
                            int afm = fold_mark();

                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStructNew");
                            wt('('); wt_id("ctx"); wt(',');
                            wt_id("_wsc"); wt('.'); wt_id("wa"); wt(',');
                            wt_int(fn); wt(','); wt_int(os); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            /* The initialiser stores that follow write the
                               columns as plain memory through the data
                               pointer - one resolve instead of one helper
                               (and one column scan) per field. */
                            wt_id("_sdp"); wt('='); wt_id("JS_WhaleStructDataPtr");
                            wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt_int(0); wt(')'); wt(';');
                            fold_commit(afm);
                            whale_str_fresh = os;
                            whale_str_fresh_n = fn;
                            for (k = 0; k < fn; k++)
                                whale_str_fresh_atoms[k] = whale_str_atoms[k];
                        }
                        }
                        cur[var_count + sp] = WHALE_OBJ_T(os);
                        sp++;
                        break;
                    }
                }
                /* Frame columns only for an object that stays inside this
                   function. When the object escapes (the function hands it
                   back) the arm above builds a real struct; falling through to
                   here instead left a struct-typed slot that never held an
                   object, and JS_WhaleObjGet then returned undefined. */
                if (!whale_dbg_env("WHALE_NO_UNBOX") && !whale_ret_obj_g && mono &&
                    (whale_call_n == 0 || pos > whale_call_pos[whale_call_n - 1])) {
                    /* This literal's own define_field set, from pass 1. Falling
                       back to the access-site union only when the literal's build
                       could not be scanned - an object that arrives from a call
                       and is stored into a local has no literal here at all. */
                    int own = -1, oi;
                    int fn;

                    for (oi = 0; oi < whale_obj_atoms_cnt; oi++)
                        if (whale_obj_pos[oi] == pos) { own = oi; break; }
                    if (own >= 0) {
                        fn = whale_obj_atoms_n[own];
                        if (fn > WHALE_ATOM_MAX)
                            fn = WHALE_ATOM_MAX;
                        memcpy(whale_str_atoms, whale_obj_atoms[own],
                               (size_t)fn * sizeof(whale_str_atoms[0]));
                    } else {
                        fn = whale_str_n > 0
                            ? whale_str_n
                            : whale_layout_from_sites(whale_field_sites,
                                                      whale_field_sites_n,
                                                      whale_str_atoms,
                                                      WHALE_ATOM_MAX,
                                                      info->prefer_gcc ? 0 : 40);
                    }
                    /* This object's own range of the column pool. Two objects with
                       the same field names must not share columns. */
                    int base = whale_pool_next;

                    if (fn > 0 && base + fn <= whale_col_declared) {
                        int k, pfm = fold_mark();

                        for (k = 0; k < fn; k++) {
                            /* sp is the presence flag: a field nobody assigned must
                               not read as a number. The columns themselves were
                               declared and zeroed in the prologue. */
                            wt_arr("sp", base + k); wt('='); wt_int(0); wt(';');
                            wt_col(base + k); wt('='); wt_int(0); wt(';');
                        }
                        fold_commit(pfm);
                        whale_str_n = fn;
                        whale_slot_register(os, base, fn, whale_str_atoms);
                        whale_str_slot = os;
                        cur[var_count + sp] = WHALE_STRUCT_T(os);
                        sp++;
                        break;
                    }
                }
                {
                    int fm = fold_mark();
                    int ridx = -1;
                    int hd = (whale_loop_depth > 0)
                        ? whale_loops[whale_loop_depth - 1].head_pos : -1;

                    /* In-loop object reuse: when this OP_object is the
                       recognised build of a reuse loop, the slot is reused
                       across trips - first trip builds, later trips skip
                       (the object is still there from the last trip). The
                       ridx maps the loop head to a _wsc.ru[] mark (4 cap;
                       more reuse loops keep per-trip allocation). */
                    if (whale_loop_depth > 0) {
                        if (hd >= 0 && hd <= len && whale_loop_reuse[hd].ok &&
                            whale_loop_reuse[hd].objpos == pos)
                            ridx = whale_reuse_ridx(hd);
                    }
                    if (ridx >= 0) {
                        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ru", ridx); wt(')'); wt('{');
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        wt_arr("ru", ridx); wt('='); wt_int(1); wt(';');
                        wt('}');
                    } else if (whale_build_literal_ok(whale_obj_atoms_n, whale_obj_atoms_cnt,
                                                      whale_obj_pos, whale_obj_end,
                                                      targets, len, pos,
                                                      &whale_build_expect)) {
                        whale_build_pending = os;
                        whale_build_n = 0;
                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[fuse] pos=%d slot=%d expect=%d\n",
                                    pos, os, whale_build_expect);
                    } else {
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    }
                    fold_commit(fm);
                }
                whale_plain_slots |= (uint64_t)1 << os;
                cur[var_count + sp] = WHALE_OBJ_T(os);
                sp++;
            }
            break;

        /* The function prologue. The parser emits these to initialise `this`,
           `this.active_func`, the home object, `arguments` and the var object,
           and they come first in the bytecode - so a function whose prologue
           has one lost its JIT before running a single instruction. They were
           432 of the 548 refusals in the Vite census, 429 of them at position
           0, and no amount of work deeper in the generator could reach them.

           The engine helper answers every variant from the frame except
           new.target, which JS_CallInternal keeps in its own locals; that one
           refuses here, at compile time, rather than deopting on every call. */
        case OP_push_this:
            {
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhalePushThis");
                    wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_VAL_T(os);
                whale_slot_this[os] = 1;
                /* The receiver is an implicit argument: a function that reads it
                   is not a function of its declared arguments, so memoising it
                   by argc/argv would answer the first receiver's fields for
                   every later one. Measured: `get(){ return this.x; }` read as
                   1, 2, 2 for a, b, c once compiled. */
                whale_gen_pure = 0;
                sp++;
            }
            break;

        case OP_special_object:
            {
                int sarg = (int)pc[pos + 1];
                int os;

                if (sarg == JS_WhaleSpecialObjectNewTarget())
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleSpecialObject");
                    wt('('); wt_id("ctx"); wt(','); wt_int(sarg); wt(',');
                    wt_int(os); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
            }
            break;

        /* `check_ctor`: the prologue of a class constructor, emitted before
           anything else, and it pops and pushes nothing - it only raises a
           TypeError when the function was called without `new`. That answer is
           one flag on the frame (sf->is_constructor, set by JS_CallInternal
           from the call flags), so it costs one helper call and no slot.

           Without this arm every class constructor - and every `new` that
           reaches one - fell back to the interpreter at position 0, which is
           the same shape that made OP_special_object the largest refusal in
           the census. */
        case OP_check_ctor:
            {
                int fm = fold_mark();

                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCheckCtor");
                wt('('); wt_id("ctx"); wt(')'); wt(')'); wt('{');
                wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                fold_commit(fm);
            }
            break;

        /* `define_class`: [parent, ctor_bfunc] -> [ctor, proto].

           This is the instruction a class statement compiles to, and without it
           every script containing a class definition fell back at position 0 -
           which is most real projects (a class is the ordinary way to write a
           component or a helper). The helper does the whole engine dance
           (js_op_define_class) and parks the two results. */
        case OP_define_class:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int class_flags = (int)pc[pos + 5];
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];
                int ctor_slot, proto_slot;

                if (!WHALE_IS_SLOT(ta) || !WHALE_IS_SLOT(tb))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_objs >= WHALE_CALL_BASE - 1)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                ctor_slot = whale_objs++;
                proto_slot = whale_objs++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleDefineClass");
                    wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                    wt_int(WHALE_SLOT(tb)); wt(','); wt_int(atom); wt(',');
                    wt_int(class_flags); wt(','); wt_int(ctor_slot); wt(',');
                    wt_int(proto_slot); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp - 2] = WHALE_VAL_T(ctor_slot);
                cur[var_count + sp - 1] = WHALE_VAL_T(proto_slot);
            }
            break;

        /* `define_method`: [obj, value] -> [obj]. */
        case OP_define_method:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int op_flags = (int)pc[pos + 5];
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];

                if (!WHALE_IS_SLOT(ta) || !WHALE_IS_SLOT(tb))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleDefineMethod");
                    wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                    wt_int(WHALE_SLOT(tb)); wt(','); wt_int(atom); wt(',');
                    wt_int(op_flags); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                sp--;   /* value consumed, object stays */
            }
            break;

        /* `set_home_object`: [obj, func] -> [obj, func]; sets func's home. */
        case OP_set_home_object:
            {
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];

                if (!WHALE_IS_SLOT(ta) || !WHALE_IS_SLOT(tb))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleSetHomeObject");
                    wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                    wt_int(WHALE_SLOT(tb)); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
            }
            break;

        /* `close_loc`: close_lexical_var - nothing on the stack, one helper. */
        case OP_close_loc:
            {
                int idx = (int)whale_get_u16(pc + pos + 1);
                int fm = fold_mark();

                if (idx < 0 || idx >= var_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                wt_id("JS_WhaleCloseLoc"); wt('('); wt_id("ctx"); wt(',');
                wt_int(idx); wt(')'); wt(';');
                fold_commit(fm);
            }
            break;

        /* undefined: a parked value like null below. It had no case at all,
           which cost 18 refusals in the same census.

           When the very next instruction is `return`, no value is needed at
           all: `return undefined` is the same result as `return;`, and the
           slot this would have taken is often the last one the function has
           (arr_methods, array, immutable_update and objfields all bailed on
           exactly this `undefined` at objs=15). The flag tells the return arm
           to take its no-value path. */
        case OP_undefined:
            {
                int os;
                int fm;
                int nxt = (pos + sz < len) ? (int)pc[pos + sz] : -1;

                /* `return undefined` needs no value at all - it is the same
                   result as `return;`. That covers both the explicit form
                   (next instruction is OP_return) and the implicit one the
                   compiler appends to a body that falls off its end (nothing
                   follows). The slot this would have taken is often the last
                   one the function has: arr_methods, array, immutable_update
                   and objfields all bailed on exactly this `undefined` at
                   objs=15. */
                /* `pos + sz + 1 >= len` is the implicit `return undefined` the
                   compiler appends to a body that falls off its end. The +1 is
                   not slack: the bytecode this generator is handed reports one
                   byte more than the body uses (`total` is 111 bytes of real
                   instructions and len says 112), so the last real instruction
                   sits at len-2 and its `pos + sz` is len-1. */
                if (nxt == OP_return || nxt < 0 || pos + sz + 1 >= len) {
                    /* Emitted right here, not deferred to OP_return: at the end
                       of the body there is no OP_return to defer to. */
                    fm = fold_mark();
                    whale_comma_close();
                    if (ret_mixed) {
                        ret_is_undef = 1;
                        whale_ret_obj = 1;
                        wt('*'); wt_id("ret_obj"); wt('=');
                        wt_id("JS_WhaleUndefined"); wt('('); wt_id("ctx"); wt(')');
                        wt(';');
                    } else {
                        if (whale_ret_obj || ret_is_bool != -1)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        ret_is_undef = 1;
                    }
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    unreachable = 1;
                    break;
                }
                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    wt_id("JS_WhaleObjSlotUndef"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(os); wt(')'); wt(';');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
            }
            break;

        /* The two instructions that push a value the generator cannot do arithmetic
           on. Neither is a failure: the value is parked in an object slot as an
           opaque JSValue, exactly as the call path already parks a live result, and
           the type carries WHALE_T_VAL so anything downstream that does need a
           number refuses instead of computing something wrong.

           Abandoning the whole function over these is what kept vnode_build out of
           the JIT entirely - a vnode record holds a string key and a null initial
           value, so both instructions appear before the first field store. */
        case OP_null: case OP_push_empty_string:
            {
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    /* The empty string has no operand to name an atom, so it has its
                       own helper; everything else about the two is the same. */
                    wt_id(op == OP_null ? "JS_WhaleObjSlotNull"
                                        : "JS_WhaleObjSlotEmptyString");
                    wt('('); wt_id("ctx"); wt(',');
                    wt_int(os); wt(')'); wt(';');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
                /* A define_field that consumes this slot can fold the value
                   away: null and "" are compile-time constants, so the field
                   write needs neither the slot nor a value helper. */
                if (op == OP_null) {
                    whale_const_kind = WHALE_CONST_NULL;
                    whale_const_slot = os;
                } else {
                    /* the empty string's atom is only known to the engine;
                       -1 means "not a foldable constant" here, and the general
                       two-call sequence stays. */
                    whale_const_kind = WHALE_CONST_NONE;
                    whale_const_slot = -1;
                }
            }
            break;

        case OP_push_atom_value:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int os;

                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotAtom"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                cur[var_count + sp] = WHALE_VAL_T(os);
                sp++;
                /* Remember which atom this slot holds, so a following
                   `"c" + (i % 3)` can key its result cache on the constant
                   instead of re-interning the string every trip. */
                whale_last_atom_slot = os;
                whale_last_atom = atom;
                whale_const_kind = WHALE_CONST_ATOM;
                whale_const_atom = atom;
                whale_const_slot = os;
            }
            break;

        /* obj value -> obj */
        case OP_define_field:
            {
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];
                int atom = (int)whale_get_u32(pc + pos + 1);

                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[def] pos=%d ta=%d tb=%d isobj=%d slot=%d plain=%d pending=%d retobj=%d\n",
                            pos, ta, tb, WHALE_IS_OBJ(ta),
                            WHALE_IS_OBJ(ta) ? WHALE_OBJ_SLOT(ta) : -1,
                            WHALE_IS_OBJ(ta) ? (int)((whale_plain_slots >> WHALE_OBJ_SLOT(ta)) & 1) : -1,
                            whale_build_pending, whale_ret_obj_g);

                /* A literal whose whole field set is being fused into one
                   JS_WhaleObjBuild call: stage this value and emit the call at
                   the last field. Nothing allocates before that, which is the
                   entire point - the per-field helpers were the cost (146ms vs
                   28ms per 2M iterations, identical arithmetic).

                   This has to sit BEFORE the `whale_ret_obj_g` test below: a
                   function that does not hand an object back (the escape-into-
                   array shape) never takes that branch, and the fusion used to
                   be nested inside it - so it never fired for exactly the case
                   it was written for. */
                if (whale_build_pending >= 0 && WHALE_IS_OBJ(ta) &&
                    whale_build_pending == WHALE_OBJ_SLOT(ta)) {
                    if (whale_type_is_num(tb) &&
                        whale_build_n < whale_build_expect &&
                        whale_build_n < WHALE_ATOM_MAX) {
                        int bi = whale_build_n++;
                        int fm = fold_mark();

                        wt_id("_wb"); wt('['); wt_int(bi); wt(']');
                        wt('='); fold_inline(sp - 1); wt(';');
                        whale_build_atoms[bi] = atom;
                        if (tb == WHALE_T_BOOL)
                            whale_build_bool |= 1u << bi;
                        fold_commit(fm);
                        if (whale_build_n == whale_build_expect) {
                            whale_emit_build(whale_build_pending, whale_build_n,
                                             whale_build_atoms, whale_build_bool);
                            whale_build_pending = -1;
                            whale_build_n = 0;
                            whale_build_bool = 0;
                        }
                        sp--;
                        break;
                    }
                    /* Not a double - `{ id: i, cls: "c" + i % 3 }`. The fusion
                       cannot cover this literal, so allocate and flush what was
                       already staged, then let the ordinary path handle this
                       field. Without the flush the object was never allocated
                       and the field write went to a stale slot. */
                    whale_abort_build(whale_build_pending, whale_build_n,
                                      whale_build_atoms, whale_build_bool);
                    whale_build_pending = -1;
                    whale_build_n = 0;
                    whale_build_bool = 0;
                }
                /* A real (C-struct) object keeps its fields in its own columns, so a
                   literal's initialiser is a store into a column. The helper finds the
                   column from the object's offset map, and the write goes through to the
                   property as well, so the interpreter sees the same value. */
                if (whale_ret_obj_g && WHALE_IS_OBJ(ta) && whale_type_is_num(tb)) {
                    /* A plain object from the OP_object fallback arm: the
                       ordinary define - JS_WhaleStructSetNum would refuse it
                       and every call would deopt. In a reuse loop the first
                       trip defines (transition) and later trips only store
                       the value (shape unchanged, no transition, no prop-array
                       growth): the ru mark tells them apart. */
                    if (whale_plain_slots & ((uint64_t)1 << WHALE_OBJ_SLOT(ta))) {
                        int fm = fold_mark();
                        int ridx = -1;
                        int rfc = -1;
                        if (whale_loop_depth > 0) {
                            int hd = whale_loops[whale_loop_depth - 1].head_pos;

                            if (hd >= 0 && hd <= len && whale_loop_reuse[hd].ok)
                                ridx = whale_reuse_ridx(hd);
                        }
                        /* steady-state cache pair for StoreNum (only when
                           reusing: pays one pair off the budget). */
                        if (ridx >= 0) {
                            if (whale_fields >= WHALE_FIELD_CACHE)
                                ridx = -1;
                            else
                                rfc = whale_fields++;
                        }
                        fold_materialize(sp - 1);
                        if (ridx >= 0) {
                            wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ru", ridx); wt(')'); wt('{');
                            wk(JS_WK_IF); wt('('); wt('!');
                            wt_num_helper(tb, "JS_WhaleObjDefineNum", "JS_WhaleObjDefineBool");
                            wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                            wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(')');
                            wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            wt('}'); wk(JS_WK_ELSE); wt('{');
                            /* steady state: shape unchanged, so the cached
                               pointer stores with no transition (frees nothing:
                               old value is numeric, GC-owned). */
                            wk(JS_WK_IF); wt('('); wt('!');
                            wt_num_helper(tb, "JS_WhaleObjStoreNum", "JS_WhaleObjStoreBool");
                            wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                            wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(',');
                            wt('&'); wt_arr("fs", rfc); wt(','); wt('&'); wt_arr("fp", rfc);
                            wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            wt('}');
                        } else {
                            wk(JS_WK_IF); wt('('); wt('!');
                            wt_num_helper(tb, "JS_WhaleObjDefineNum", "JS_WhaleObjDefineBool");
                            wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                            wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(')');
                            wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        }
                        fold_commit(fm);
                        sp--;   /* the object stays on the stack */
                        break;
                    }
                    /* Still inside the fresh-struct window: the column is a
                       compile-time constant and the store is two plain
                       assignments through the data pointer - no helper, no
                       column scan. This is the hot shape of setField,
                       makeProps and createElement. */
                    if (whale_str_fresh == WHALE_OBJ_SLOT(ta)) {
                        int col = whale_str_col(whale_str_fresh_atoms, whale_str_fresh_n, atom);

                        if (col >= 0) {
                            int fm = fold_mark();

                            fold_materialize(sp - 1);
                            wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                            wt_op(JS_OP_DOT); wt_id("tag"); wt('=');
                            wt_int(tb == WHALE_T_BOOL ? 1 : 8); wt(';');
                            wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                            wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT);
                            if (tb == WHALE_T_BOOL) {
                                wt_id("int32"); wt('=');
                                wt('('); wk(JS_WK_INT); wt(')'); wt('(');
                                fold_inline(sp - 1); wt(')'); wt(';');
                            } else {
                                wt_id("float64"); wt('=');
                                fold_inline(sp - 1); wt(';');
                            }
                            fold_commit(fm);
                            sp--;   /* the object stays on the stack */
                            break;
                        }
                    }
                    {
                        int fm = fold_mark();

                        fold_materialize(sp - 1);
                        wk(JS_WK_IF); wt('('); wt('!');
                        wt_num_helper(tb, "JS_WhaleStructSetNum", "JS_WhaleStructSetBool");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                        wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(')');
                        wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        sp--;   /* the object stays on the stack */
                        break;
                    }
                }
                /* The fields of an unboxed struct are frame variables, not
                   properties: the literal's initialisers become direct stores into
                   the layout's columns. */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_slot_col(WHALE_STRUCT_SLOT(ta), atom);

                    if (col >= 0 && whale_type_is_num(tb)) {
                        int fm = fold_mark();

                        whale_col_struct[col] = -1;
                        whale_col_bool[col] = (tb == WHALE_T_BOOL);
                        wt_col(whale_str_L[col]); wt('='); fold_inline(sp - 1); wt(';');
                        wt_arr("sp", col); wt('='); wt_int(1); wt(';');
                        fold_commit(fm);
                        whale_sp_note(col);
                        sp--;   /* the object stays on the stack */
                        break;
                    }
                    /* A laid-out object stored into a field: record which slot it
                       lives in instead of materialising it. `v.p.a` then reads
                       `p`'s column `a` directly - see whale_col_struct. */
                    if (col >= 0 && WHALE_IS_STRUCT(tb)) {
                        int fm = fold_mark();

                        whale_col_struct[col] = WHALE_STRUCT_SLOT(tb);
                        wt_arr("sp", col); wt('='); wt_int(1); wt(';');
                        fold_commit(fm);
                        whale_sp_note(col);
                        sp--;
                        break;
                    }
                    /* A field the double domain cannot hold (`key: null`, a string,
                       a nested object). It goes to an object slot - the collector
                       sees it there - and the column's flag records mode 2. Keeping
                       the object on the frame-column path is the whole point: one
                       non-numeric field used to force a heap object per iteration
                       (measured 3ms vs 40ms for the same loop). */
                    if (col >= 0 && WHALE_IS_SLOT(tb)) {
                        int vs, fm;

                        if (whale_str_vslot[col] < 0) {
                            if (whale_objs >= WHALE_CALL_BASE)
                                { WHALE_STEP_INSTEAD_OF_BAILING(); }
                            whale_str_vslot[col] = whale_objs++;
                        }
                        vs = whale_str_vslot[col];
                        fm = fold_mark();
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(tb)); wt(',');
                        wt_int(vs); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        wt_arr("sp", col); wt('='); wt_int(2); wt(';');
                        fold_commit(fm);
                        whale_sp_note(col);
                        sp--;
                        break;
                    }
                    /* The layout cannot hold this field, so the object cannot stay a
                       layout:
                         - the atom is not one of the columns (another site widened
                           the layout), or
                         - the value is one the double domain has no room for, such as
                           the string vnode_build stores in `key`.

                       Materialise the columns into a real object once, retype the
                       object slot, and fall through to the engine path below - which
                       already knows how to store an opaque value. Every column is
                       rewritten from `sv`, so a later field of the same object
                       rebuilds whatever an earlier one put there. Abandoning the
                       function here is what kept vnode_build interpreting.

                       This block exists at the call-argument case below as well. It is
                       written out at both instead of factored out because the layout
                       state it reads - whale_str_atoms, whale_str_n,
                       whale_str_obj_slot - is local to this function. */
                    if (whale_str_obj_slot < 0) {
                        if (whale_objs >= WHALE_CALL_BASE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        whale_str_obj_slot = whale_objs++;
                    }
                    {
                        int fm = fold_mark();
                        int ms = whale_str_obj_slot, m;

                        /* One fused build instead of ObjNew + DefineNum per
                           column. The presence flags are compile-time here (a
                           column this literal assigned has sp == 1), so the
                           fields can be staged and handed over in one call -
                           the per-field helpers were the cost (measured 146ms
                           vs 28ms per 2M iterations for a two-field literal
                           that escapes, identical arithmetic). A column that
                           is not a plain double (mode 2: the value lives in an
                           object slot) keeps the old per-field path. */
                        int os = WHALE_STRUCT_SLOT(ta);
                        int base = whale_slot_base[os], nfields = whale_slot_n[os];
                        int *atoms = whale_slot_atoms[os];
                        int all_num = 1;

                        if (base < 0 || nfields <= 0 || base + nfields > whale_col_declared)
                            { whale_out_line = __LINE__; goto out; }
                        for (m = 0; m < nfields; m++) {
                            if (whale_col_struct[base + m] >= 0)
                                { whale_out_line = __LINE__; goto out; }
                            if (whale_str_vslot[base + m] >= 0)
                                all_num = 0;
                        }
                        if (all_num && nfields <= 32) {
                            unsigned bm = 0;

                            for (m = 0; m < nfields; m++) {
                                wt_id("_wb"); wt('['); wt_int(m); wt(']');
                                wt('='); wt_col(base + m); wt(';');
                                if (whale_col_bool[base + m])
                                    bm |= 1u << m;
                            }
                            fold_commit(fm);
                            whale_emit_build(ms, nfields, atoms, bm);
                        } else {
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                            wt_id("ctx"); wt(','); wt_int(ms); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            for (m = 0; m < nfields; m++)
                                whale_emit_defined_column(ms, atoms[m], base + m);
                            fold_commit(fm);
                        }
                    }
                    /* Both the tracked type and the local must be updated: the tests
                       below read `ta`, not cur[]. */
                    ta = cur[var_count + sp - 2] = (whale_ty_t)WHALE_OBJ_T(whale_str_obj_slot);
                }
                /* An object on the stack here is either a plain slot, a call's
                   result, or the one the layout above was just materialised into.
                   WHALE_IS_OBJ and WHALE_IS_VAL cover those, and WHALE_SLOT reads
                   all three because the slot is encoded the same way in each. */
                if (!WHALE_IS_SLOT(ta) && !WHALE_IS_OBJ(ta) && !WHALE_IS_VAL(ta))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (!whale_type_is_num(tb)) {
                    /* { key: "a string" }, { props: child } - the value is opaque,
                       so hand it to the engine rather than abandon the function.
                       Any slot-carrying value is accepted, not just WHALE_T_VAL:
                       an object literal built by this same function is already
                       parked in an object slot, and JS_WhaleObjDefineValue takes
                       a slot number - refusing WHALE_T_OBJ here is what kept
                       `{ type: t, props: p, key: null }` (the vnode shape) out of
                       the JIT even after the factory compiled. */
                    if (!WHALE_IS_SLOT(tb))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    /* A compile-time constant value folds into the define:
                       `{ key: null }` and `{ cls: "c" }` then cost one call
                       instead of two (park the value, then define from the
                       slot). The slot is still on the stack and the caller's
                       bookkeeping stays the same - only the emission differs. */
                    if (whale_const_slot == WHALE_SLOT(tb) &&
                        (whale_const_kind == WHALE_CONST_NULL ||
                         whale_const_kind == WHALE_CONST_ATOM)) {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!');
                        if (whale_const_kind == WHALE_CONST_NULL) {
                            wt_id("JS_WhaleObjDefineNull"); wt('(');
                            wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                            wt_int(atom); wt(')');
                        } else {
                            wt_id("JS_WhaleObjDefineAtom"); wt('(');
                            wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                            wt_int(atom); wt(','); wt_int(whale_const_atom); wt(')');
                        }
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        whale_const_kind = WHALE_CONST_NONE;
                        whale_const_slot = -1;
                        sp--;
                        break;
                    }
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineValue"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(','); wt_int(atom);
                        wt(','); wt_int(WHALE_SLOT(tb)); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    whale_const_kind = WHALE_CONST_NONE;
                    whale_const_slot = -1;
                    sp--;
                    break;
                }
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!');
                    wt_num_helper(tb, "JS_WhaleObjDefineNum", "JS_WhaleObjDefineBool");
                    wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(','); wt_int(atom); wt(',');
                    wt_num_val(tb, sp - 1); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                whale_const_kind = WHALE_CONST_NONE;
                whale_const_slot = -1;
                sp--;   /* the object stays on the stack */
            }
            break;

        /* obj value -> nothing */
        case OP_put_field:
            {
                int ta = cur[var_count + sp - 2];
                int tb = cur[var_count + sp - 1];
                int atom = (int)whale_get_u32(pc + pos + 1);

                /* A real (C-struct) object's field is one column of its own storage, so
                   the store is one call that finds the column from the object's offset
                   map. Same code whether the object was built here or handed in by
                   another compiled function - the columns travel with it. */
                if (whale_ret_obj_g && WHALE_IS_OBJ(ta) && whale_type_is_num(tb)) {
                    if (whale_plain_slots & ((uint64_t)1 << WHALE_OBJ_SLOT(ta))) {
                        /* plain object: the ordinary property store */
                        int fm = fold_mark();

                        fold_materialize(sp - 1);
                        wk(JS_WK_IF); wt('('); wt('!');
                        wt_num_helper(tb, "JS_WhaleObjDefineNum", "JS_WhaleObjDefineBool");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                        wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        sp -= 2;
                        break;
                    }
                    if (whale_str_fresh == WHALE_OBJ_SLOT(ta)) {
                        int col = whale_str_col(whale_str_fresh_atoms, whale_str_fresh_n, atom);

                        if (col >= 0) {
                            int fm = fold_mark();

                            fold_materialize(sp - 1);
                            wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                            wt_op(JS_OP_DOT); wt_id("tag"); wt('=');
                            wt_int(tb == WHALE_T_BOOL ? 1 : 8); wt(';');
                            wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                            wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT);
                            if (tb == WHALE_T_BOOL) {
                                wt_id("int32"); wt('=');
                                wt('('); wk(JS_WK_INT); wt(')'); wt('(');
                                fold_inline(sp - 1); wt(')'); wt(';');
                            } else {
                                wt_id("float64"); wt('=');
                                fold_inline(sp - 1); wt(';');
                            }
                            fold_commit(fm);
                            sp -= 2;
                            break;
                        }
                    }
                    {
                        int fm = fold_mark();

                        fold_materialize(sp - 1);
                        wk(JS_WK_IF); wt('('); wt('!');
                        wt_num_helper(tb, "JS_WhaleStructSetNum", "JS_WhaleStructSetBool");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                        wt_int(atom); wt(','); wt_num_val(tb, sp - 1); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        sp -= 2;
                        break;
                    }
                }
                /* A struct field is a frame variable: the store is one
                   assignment - no shape check, no pointer chase, no tag branch.
                   That is the whole point of laying the object out. The flag
                   write stays - unless the access is field-stable (the shape
                   proves presence on every trip, so the runtime flag never
                   changes): then the emission is just the column store, and
                   the note stays so later reads in this segment keep their
                   no-branch form. */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_slot_col(WHALE_STRUCT_SLOT(ta), atom);

                    if (col < 0 || !whale_type_is_num(tb))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    {
                        int fm = fold_mark();
                        int colstable = whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)));

                        wt_col(whale_str_L[col]); wt('='); fold_inline(sp - 1); wt(';');
                        whale_col_bool[col] = (tb == WHALE_T_BOOL);
                        if (!colstable) {
                            wt_arr("sp", col); wt('='); wt_int(1); wt(';');
                        }
                        fold_commit(fm);
                        whale_sp_note(col);
                    }
                    sp -= 2;
                    break;
                }
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[put] pos=%d ta=%d slot=%d tb=%d isnum=%d fields=%d isobj=%d\n",
                            pos, ta, WHALE_IS_SLOT(ta), tb, whale_type_is_num(tb),
                            whale_fields, WHALE_IS_OBJ(ta));
                /* A store this generator cannot lower - an operand that is
                   neither a number nor a parked value, or a shape it has no
                   cache left for - is handed to the engine as one instruction
                   instead of abandoning the function (see whale_step_emit). */
                /* A laid-out struct must not be handed to the engine here: its type is
                   deliberately not part of WHALE_IS_SLOT (a struct has no JSValue in a
                   slot), so `!WHALE_IS_SLOT(ta)` is true for it and this test used to
                   take it - the step fallback ran before the struct branch below ever
                   saw it. Every field store on an unboxed object went through the
                   interpreter that way, which is why `objfields` was unboxed on paper
                   and interpreted in practice. */
                if ((!WHALE_IS_STRUCT(ta) &&
                     (!WHALE_IS_SLOT(ta) || whale_fields >= WHALE_FIELD_CACHE ||
                      (!whale_type_is_num(tb) && !WHALE_IS_VAL(tb)))) &&
                    whale_step_emit(OP_put_field, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                if (!WHALE_IS_SLOT(ta))
                    { whale_out_line = __LINE__; goto out; }
                if (whale_fields >= WHALE_FIELD_CACHE)
                    { whale_out_line = __LINE__; goto out; }
                if (!whale_type_is_num(tb) && !WHALE_IS_VAL(tb))
                    { whale_out_line = __LINE__; goto out; }
                {
                    int fc = whale_fields++;
                    int fm;
                    /* Poly-2 second pair: only when the warm-up saw exactly two
                       shapes here (each pair holds one resolved pointer). Costs
                       one more pair off the 24-pair budget; -1 keeps the
                       single-pair path. */
                    int fc2 = -1;

                    if (whale_prof_two_shapes((unsigned)(pos + 1)) &&
                        whale_fields < WHALE_FIELD_CACHE) {
                        fc2 = whale_fields++;
                        whale_prof_two_off = (unsigned)(pos + 1);
                    }

                    /* `stable` means "the shape cannot change for the rest of
                       this function", which was proved about a local literal.
                       An object that came from a call is not one, so it always
                       keeps its shape check.
                       Object locals always travel as VAL slots (put_loc unifies
                       to VAL_T, never OBJ), so WHALE_IS_OBJ alone is dead - it
                       never fires for a local. A VAL slot is equally stable
                       when no loop body can swap its identity: no calls (escape
                       + reshape from outside) and no fresh object or store
                       into an object local inside a loop (whale_loop_shape_
                       dirty). Field-value stores (put_field) never touch the
                       identity, so plain `o.x += v` traffic stays stable.
                       The call gate is bytecode calls only (has_bcall): helper
                       calls from lowering (fmod/ObjShape/fieldPtr) cannot
                       reshape user objects, while gating on has_call would
                       close stability for exactly the object loops it helps -
                       every one of them lowers field access to helpers. */
                    /* In a reuse loop the object's shape is fixed after the
                       first trip (same slot reused, fields only overwritten):
                       resolve once, then store straight through the cached
                       pointer. The ru mark (set by the loop's OP_object when
                       it built) tells them apart. Outside reuse the resolve
                       runs every trip as before. */
                    {
                        int ridx = -1;

                        if (whale_loop_depth > 0) {
                            int hd = whale_loops[whale_loop_depth - 1].head_pos;

                            if (hd >= 0 && hd <= len && whale_loop_reuse[hd].ok)
                                ridx = whale_reuse_ridx(hd);
                        }
                        if (ridx >= 0)
                            fold_obj_field_resolve(WHALE_SLOT(ta), atom, fc, fc2, 1);
                        else
                            fold_obj_field_resolve(WHALE_SLOT(ta), atom, fc, fc2,
                                                   whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)) || whale_loop_stable_here()));
                    }
                    fm = fold_mark();
                    if (whale_type_is_num(tb)) {
                        /* the value is a double here, and the old one was a number
                           too (anything else deopted above). In a reuse loop
                           the tag is already 8 from the first trip, so only
                           the value store runs on later trips - the ru mark
                           guards the tag write the same way. */
                        {
                            int hd2 = (whale_loop_depth > 0)
                                ? whale_loops[whale_loop_depth - 1].head_pos : -1;
                            int ridx2 = (hd2 >= 0 && hd2 <= len && whale_loop_reuse[hd2].ok)
                                ? whale_reuse_ridx(hd2) : -1;

                            if (ridx2 >= 0) {
                                wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ru", ridx2); wt(')'); wt('{');
                                wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
                                wt('}');
                            } else {
                                wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
                            }
                        }
                        wt_arr("fp", fc); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt('=');
                        fold_inline(sp - 1); wt(';');
                    } else {
                        /* an opaque value - a string, a null, a value from a call.
                           Hand the store to the engine rather than abandon the
                           function; the cache pair is what the resolve above filled
                           in for the numeric path too. */
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjStoreValue"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(','); wt_int(atom); wt(',');
                        wt_int(WHALE_VAL_SLOT(tb)); wt(',');
                        wt('&'); wt_arr("fs", fc); wt(','); wt('&'); wt_arr("fp", fc);
                        wt(')'); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    }
                    fold_commit(fm);
                }
                sp -= 2;
            }
            break;

        /* obj -> obj value. This is the shape `o.a += x` compiles to: the object
           stays on the stack under the value so the store can follow. */
        case OP_get_field2:
            {
                int ta = cur[var_count + sp - 1];
                int atom = (int)whale_get_u32(pc + pos + 1);
                int fc, nm;

                /* A real (C-struct) receiver: the receiver keeps its slot and the column
                   is pushed above it. The helper finds the column from the object's
                   offset map, so this is the same code whether the object was built here
                   or handed in by another compiled function. */
                if (whale_ret_obj_g && WHALE_IS_OBJ(ta)) {
                    nm = whale_vserial++;
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStructFieldNum");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                        wt_int(atom); wt(','); wt('&'); wt_arr("v", nm); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    whale_vname[sp] = nm;
                    whale_vmat[sp] = 1;
                    whale_vexpr[sp].inv = 0;   /* a memory read */
                    cur[var_count + sp] = WHALE_T_NUM;
                    sp++;
                    break;
                }
                /* A method read off a parked value: `console.log(x)` is
                   get_var console (a VAL slot); get_field2 log; <args>;
                   call_method. The receiver stays where it is (that is what the
                   `2` means) and the method is parked in a slot of its own,
                   which is exactly what call_method accepts. Without this arm
                   the read fell through to the numeric helper below, deopted,
                   and every function that logs - which is most module wrappers
                   and every test script - stayed interpreted.

                   Gated on the call actually following, because the numeric arm
                   below is the right answer for an ordinary `o.field` that the
                   rest of the body treats as a number. */
                if (WHALE_IS_SLOT(ta) && whale_fields < WHALE_FIELD_CACHE &&
                    whale_feeds_method_call(pc, len, pos + sz)) {
                    int os = whale_objs++;

                    if (os < WHALE_CALL_BASE) {
                        int fm = fold_mark();

                        fc = whale_fields++;
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjFieldVal");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                        wt_int(atom); wt(',');
                        wt('&'); wt_arr("fs", fc); wt(','); wt('&'); wt_arr("fp", fc); wt(',');
                        wt_int(os); wt(','); wt_id("deopt"); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        cur[var_count + sp] = WHALE_VAL_T(os);
                        sp++;
                        break;
                    }
                    whale_objs--;
                    whale_fields--;
                }
                /* A receiver this generator cannot name (a boolean, a function
                   it just produced, anything the numeric domain holds) is one
                   instruction handed to the engine, not a reason to abandon the
                   function. `get_field2` keeps the receiver and pushes the value,
                   which the step path now covers. */
                if (!WHALE_IS_SLOT(ta) && !WHALE_IS_STRUCT(ta) &&
                    whale_step_emit(OP_get_field2, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                /* The receiver stays on the stack under the value - that is what
                   `get_field2` is for - so a struct receiver keeps its slot type
                   and the field value is pushed above it. */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_slot_col(WHALE_STRUCT_SLOT(ta), atom);

                    if (col < 0 || whale_vserial >=
                        stack_size + WHALE_INLINE_EXTRA + WHALE_VTAIL(len))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    nm = whale_vserial++;
                    {
                        int fm = fold_mark();

                        /* Skip the check when this segment already proved the
                           column present (whale_sp_known/note) - objfields'
                           read-after-write of one column then compiles to just
                           the copy, with no branch at all. A field-stable
                           access skips it too: the shape proves the column
                           present on every trip (the loop pre-fill ran once
                           outside), so neither the check nor the flag write
                           is needed - but the note stays, so later reads in
                           this segment keep their no-branch form. */
                        if (!whale_sp_known(col) && !whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)))) {
                            wk(JS_WK_IF); wt('('); wt('!'); wt_arr("sp", col); wt(')'); wt('{');
                            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            whale_sp_note(col);
                        } else {
                            whale_sp_note(col);
                        }
                        wt_arr("v", nm); wt('='); wt_col(whale_str_L[col]); wt(';');
                        fold_commit(fm);
                        whale_vname[sp] = nm;
                        whale_vmat[sp] = 1;
                        whale_vexpr[sp].inv = 0;   /* a memory read */
                    }
                    cur[var_count + sp] = WHALE_T_NUM;
                    sp++;
                    break;
                }
                if (!WHALE_IS_SLOT(ta))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_fields >= WHALE_FIELD_CACHE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                fc = whale_fields++;
                nm = whale_vserial++;
                /* VAL slots ride the same stability as OBJ (see the resolve
                   site above: locals unify to VAL, so IS_OBJ alone is dead).
                   Poly-2 second pair when the site saw two shapes (each pair
                   holds one resolved pointer); -1 keeps the single pair. */
                {
                    int fc2 = -1;

                    if (whale_prof_two_shapes((unsigned)(pos + 1)) &&
                        whale_fields < WHALE_FIELD_CACHE) {
                        fc2 = whale_fields++;
                        whale_prof_two_off = (unsigned)(pos + 1);
                    }
                    fold_obj_field_load(WHALE_SLOT(ta), atom, fc, fc2, nm,
                                        whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)) || whale_loop_stable_here()));
                }
                whale_vname[sp] = nm;
                whale_vmat[sp] = 1;
                cur[var_count + sp] = WHALE_T_NUM;
                sp++;
            }
            break;

        /* obj -> value */
        case OP_get_field:
            {
                int ta = cur[var_count + sp - 1];
                int atom = (int)whale_get_u32(pc + pos + 1);
                int fc, nm, use;

                /* A nested record: `v.props.id`. The value of `props` is an
                   object, not a number, so the numeric helper below can only
                   deopt on it - and then the whole `get_field; get_field` chain
                   fell to the per-instruction step path (four engine calls per
                   node in vnode_build). Read it as a parked value instead. */
                if ((WHALE_IS_OBJ(ta) || WHALE_IS_VAL(ta)) &&
                    whale_fields < WHALE_FIELD_CACHE) {
                    /* Whether the value is consumed as a value or as a number
                       decides which arm below can be taken - see
                       whale_consumes_value_at. 2 means the walk could not tell;
                       neither arm is then safe (the numeric one deopts after
                       this run already wrote a field, the value one may not
                       lower), so the instruction goes to the engine.

                       `return c._d` was missing and broke every function of the
                       form `function f(o) { return o.field; }` once compiled
                       (measured: `getDict(c) { return c._d; }` answered 0 with a
                       real object behind the field). `s.length` was missing the
                       same way: `this.i < this.s.length` read `s` as a number,
                       then answered from re-run state. */
                    use = whale_consumes_value_at(pc, len, pos + sz);
                    if (use == 2) {
                        if (whale_step_emit(OP_get_field, pos, &sp, cur,
                                            var_count, stack_size, handler))
                            break;
                        whale_out_line = __LINE__; goto out;
                    }
                    if (use == 1) {
                        int os = whale_objs++;

                        fc = whale_fields++;
                        if (os < WHALE_CALL_BASE) {
                            int fm = fold_mark();

                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjFieldVal");
                            wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(ta)); wt(',');
                            wt_int(atom); wt(',');
                            wt('&'); wt_arr("fs", fc); wt(','); wt('&'); wt_arr("fp", fc); wt(',');
                            wt_int(os); wt(','); wt_id("deopt"); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(fm);
                            fold_forget(sp - 1);
                            cur[var_count + sp - 1] = WHALE_VAL_T(os);
                            break;
                        }
                        whale_objs--;
                        whale_fields--;
                    }
                }
                /* A real (C-struct) object's field is one column of its own storage: one
                   call that finds the column from the object's offset map and reads it.
                   A reserved column reads undefined; the helper refuses anything that is
                   not a plain number, and the ordinary path below takes over then. The
                   same code whether the object was built here or handed in by another
                   compiled function.

                   The fresh-window arm also serves a function that does not return an
                   object: the window can only have been opened by a StructNew, and
                   that is exactly what an inlined factory leaves behind. Without the
                   second half of the test the render loop - which returns a number -
                   never saw the columns of the vnode it had just built. */
                if (WHALE_IS_SLOT(ta) &&
                    (whale_ret_obj_g || whale_str_fresh == WHALE_SLOT(ta))) {
                    /* Fresh window: the read is the column through the data
                       pointer - `t.v` in `t.u = t.v * 3` right after the
                       literal was built. Tag-checked inline, no helper. */
                    if (whale_str_fresh == WHALE_SLOT(ta)) {
                        int col = whale_str_col(whale_str_fresh_atoms, whale_str_fresh_n, atom);
                        int nm;

                        if (col >= 0) {
                            nm = whale_vserial++;
                            {
                                int fm = fold_mark();

                                wt_arr("v", nm); wt('=');
                                wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                                wt_op(JS_OP_DOT); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(8); wt('?');
                                wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                                wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64");
                                wt(':'); wt('('); wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                                wt_op(JS_OP_DOT); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(0); wt('?');
                                wt('('); wk(JS_WK_DOUBLE); wt(')'); wt_id("_sdp"); wt('['); wt_int(col); wt(']');
                                wt_op(JS_OP_DOT); wt_id("u"); wt_op(JS_OP_DOT); wt_id("int32");
                                wt(':'); wt_id("JS_WhaleObjValueNum"); wt('('); wt_id("ctx"); wt(',');
                                wt('&'); wt_id("_sdp"); wt('['); wt_int(col); wt(']'); wt(','); wt_id("deopt"); wt(')');
                                /* close the `tag == 0 ? ... : ...` group opened
                                   above. Without it the emitted C is
                                   `a ? x : (b ? y : f(...) ;` - an unbalanced
                                   paren that TCC rejects, so the whole unit
                                   falls back to the interpreter. This arm was
                                   unreachable until the fresh window started
                                   surviving an inlined factory's return. */
                                wt(')');
                                wt(';');
                                wk(JS_WK_IF); wt('('); wt('*'); wt_id("deopt"); wt(')');
                                wk(JS_WK_RETURN); wt_int(0); wt(';');
                                fold_commit(fm);
                            }
                            whale_vname[sp - 1] = nm;
                            whale_vmat[sp - 1] = 1;
                            whale_vexpr[sp - 1].inv = 0;   /* a memory read */
                            cur[var_count + sp - 1] = WHALE_T_NUM;
                            break;
                        }
                    }
                    nm = whale_vserial++;
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleStructFieldNum");
                        wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_OBJ_SLOT(ta)); wt(',');
                        wt_int(atom); wt(','); wt('&'); wt_arr("v", nm); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    whale_vname[sp - 1] = nm;
                    whale_vmat[sp - 1] = 1;
                    whale_vexpr[sp - 1].inv = 0;   /* a memory read */
                    cur[var_count + sp - 1] = WHALE_T_NUM;
                    break;
                }
                /* A struct field is a frame variable: one load, with a presence
                   flag in place of a tag branch. The flag matters because a field
                   the layout reserves but this object never assigned must not read
                   as a number. */
                if (WHALE_IS_STRUCT(ta)) {
                    int col = whale_slot_col(WHALE_STRUCT_SLOT(ta), atom);
                    int fm;

                    if (col < 0)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    /* A field holding another laid-out object: the read yields
                       that object's slot, so a following `.x` resolves to its
                       column - no allocation and no helper. */
                    if (whale_col_struct[col] >= 0) {
                        fold_forget(sp - 1);
                        cur[var_count + sp - 1] = WHALE_STRUCT_T(whale_col_struct[col]);
                        break;
                    }
                    /* The presence flag is a statement, so it is emitted on its own,
                       closed off with a commit. It also has to come first: it reads
                       sp[col], which nothing in the expression below touches.
                       Skip it when this segment already proved the column (same
                       rule as the get_field2 arm above), or when the access is
                       field-stable (shape-proved presence on every trip; the
                       note stays so later reads keep their form). */
                    if (!whale_sp_known(col) && !whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)))) {
                        fm = fold_mark();
                        wk(JS_WK_IF); wt('('); wt('!'); wt_arr("sp", col); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        whale_sp_note(col);
                    } else {
                        whale_sp_note(col);
                    }
                    /* A column whose value is not a number: it lives in an object
                       slot, so the read produces a parked value. This is a
                       compile-time property of the layout (vslot[col] is set when
                       the field was stored), not a runtime mode, so no branch is
                       needed - the consumer sees a VAL and reads a field of it or
                       stores it. `v.props` is the shape this exists for. */
                    if (whale_str_vslot[col] >= 0) {
                        fold_forget(sp - 1);
                        cur[var_count + sp - 1] = WHALE_VAL_T(whale_str_vslot[col]);
                        break;
                    }
                    /* The column is the value. It is a register scalar already, so
                       reading it where it is used costs one operand - copying it into
                       _ws.v[] first put a store and a reload on every field access,
                       and it is the round trip, not the arithmetic, that a chain of
                       field reads pays for. Same rule as a deferred local: the column
                       stays in the expression until its length ceiling is hit or the
                       block ends, and fold_materialize() gives it a real slot then. */
                    fm = fold_mark();
                    wt_col(whale_str_L[col]);
                    /* A memory read: the column can change between iterations
                       (a store through another slot), so never invariant. */
                    fold_set(sp - 1, fm, 0);
                    cur[var_count + sp - 1] = WHALE_T_NUM;
                    break;
                }
                /* Refusals below (the receiver is not an object slot, or the
                   cache is full) become one instruction handed to the engine - but
                   not a laid-out struct, whose type is deliberately outside
                   WHALE_IS_SLOT. Same trap as the store: the step fallback came
                   first and took every read on an unboxed object. */
                if (!WHALE_IS_STRUCT(ta) &&
                    (!WHALE_IS_SLOT(ta) || whale_fields >= WHALE_FIELD_CACHE) &&
                    whale_step_emit(OP_get_field, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                if (!WHALE_IS_SLOT(ta))
                    { whale_out_line = __LINE__; goto out; }
                if (whale_fields >= WHALE_FIELD_CACHE)
                    { whale_out_line = __LINE__; goto out; }
                fc = whale_fields++;
                nm = whale_vserial++;
                /* VAL slots ride the same stability as OBJ (see the resolve
                   site above: locals unify to VAL, so IS_OBJ alone is dead).
                   Poly-2 second pair when the site saw two shapes (each pair
                   holds one resolved pointer); -1 keeps the single pair. */
                {
                    int fc2 = -1;

                    if (whale_prof_two_shapes((unsigned)(pos + 1)) &&
                        whale_fields < WHALE_FIELD_CACHE) {
                        fc2 = whale_fields++;
                        whale_prof_two_off = (unsigned)(pos + 1);
                    }
                    fold_obj_field_load(WHALE_SLOT(ta), atom, fc, fc2, nm,
                                        whale_field_stable(ta, whale_shape_stable || whale_prof_one_shape((unsigned)(pos + 1)) || whale_loop_stable_here()));
                }
                whale_vname[sp - 1] = nm;
                whale_vmat[sp - 1] = 1;
                whale_vexpr[sp - 1].inv = 0;   /* a memory read */
                cur[var_count + sp - 1] = WHALE_T_NUM;
            }
            break;

        /* --- packed arrays -----------------------------------------------------
           Front-end code is full of `a = []; for (i < n) a[i] = ...` and the
           matching scan. The elements are JSValue, so the value handling is the
           same as the object path's; only the structure needs the engine. */
        case OP_array_from:
            {
                int argc = (int)whale_get_u16(pc + pos + 1);
                int os, k;

                if (argc < 0)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                os = whale_objs++;
                /* The elements are already on the operand stack - `[a, b, c]`
                   compiles to <a> <b> <c> array_from 3 - so they are stored into
                   the fresh array from there, in place. Nothing has to be
                   materialised first: JS_WhaleArrSetNum takes a double and
                   JS_WhaleArrSetVal takes a parked slot, which are exactly the
                   two forms an operand can be in. */
                for (k = 0; k < argc; k++) {
                    int tk = cur[var_count + sp - argc + k];

                    if (!whale_type_is_num(tk) && !WHALE_IS_SLOT(tk))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                }
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrNew"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                for (k = 0; k < argc; k++) {
                    int tk = cur[var_count + sp - argc + k];
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!');
                    if (whale_type_is_num(tk)) {
                        wt_num_helper(tk, "JS_WhaleArrSetNum", "JS_WhaleArrSetBool");
                        wt('('); wt_id("ctx"); wt(',');
                        wt_int(os); wt(','); wt_int(k); wt(',');
                        wt_num_val(tk, sp - argc + k); wt(')');
                    } else {
                        wt_id("JS_WhaleArrSetVal"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(os); wt(','); wt_int(k); wt(',');
                        wt_int(WHALE_SLOT(tk)); wt(')');
                    }
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                }
                /* the elements are consumed by the literal */
                sp -= argc;
                cur[var_count + sp] = WHALE_ARR_T(os);
                sp++;
            }
            break;

        /* obj -> length */
        case OP_get_length:
            {
                int ta = cur[var_count + sp - 1];
                int os, nm;

                /* A length that is not this generator's packed array: the
                   engine knows how to ask, so hand it the one instruction
                   rather than stopping compilation here. */
                if (!WHALE_IS_ARR(ta) &&
                    whale_step_emit(OP_get_length, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                if (!WHALE_IS_ARR(ta))
                    { whale_out_line = __LINE__; goto out; }
                os = WHALE_OBJ_SLOT(ta);
                nm = whale_vserial++;
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ai", os); wt(')'); wt('{');
                    wt_arr("ap", os); wt('='); wt_id("JS_WhaleArrPtr"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("an", os); wt(')'); wt(';');
                    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ap", os); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_arr("ai", os); wt('='); wt_int(1); wt(';');
                    wt('}');
                    wt_arr("v", nm); wt('='); wt_arr("an", os); wt(';');
                    fold_commit(fm);
                    whale_vname[sp - 1] = nm;
                    whale_vmat[sp - 1] = 1;
                    whale_vexpr[sp - 1].inv = 0;   /* a memory read */
                }
                cur[var_count + sp - 1] = WHALE_T_NUM;
            }
            break;

        case OP_insert3:
            /* insert3; put_array_el leaves just the assignment result.
               The step consumes copies, so the original slot stays live. */
            if (pos + 1 >= len || pc[pos + 1] != OP_put_array_el ||
                targets[pos + 1] || !whale_parked_assignment(cur + var_count, sp))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            t = cur[var_count + sp - 1];
            if (!whale_step_emit(OP_put_array_el, pos + 1, &sp, cur, var_count,
                                 stack_size, handler))
                { whale_out_line = __LINE__; goto out; }
            cur[var_count + sp] = (whale_ty_t)t;
            fold_forget(sp);
            sp++;
            sz++;
            break;

        /* arr[idx] = v on a typed array, or on a packed array */
        case OP_put_array_el:
            {
                int ta = cur[var_count + sp - 3];
                int tb = cur[var_count + sp - 2];
                int tc = cur[var_count + sp - 1];
                int os, tk;

                /* What makes either branch below refuse - a non-numeric index or
                   value, or a container this generator does not know - becomes
                   one instruction handed to the engine. */
                if ((!whale_type_is_num(tb) || !whale_type_is_num(tc) ||
                     (!WHALE_IS_ARR(ta) && !WHALE_IS_SLOT(ta))) &&
                    whale_step_emit(OP_put_array_el, pos, &sp, cur, var_count,
                                    stack_size, handler))
                    break;
                if (WHALE_IS_ARR(ta)) {
                    if (!whale_type_is_num(tb))
                        { whale_out_line = __LINE__; goto out; }
                    if (!whale_type_is_num(tc)) {
                        /* `out[i] = t` with t an object (or any parked value):
                           one helper store out of the slot. This is the shape
                           objshape's escaped() phase is - without it every
                           function that keeps an object in an array is
                           refused. A STRUCT value (frame columns, no JSValue
                           in any slot) cannot travel this way: materialise it
                           into the shared object slot first (same pattern as
                           the call-argument case above), then store that. */
                        int mtc = tc;

                        if (WHALE_IS_STRUCT(tc)) {
                            if (whale_str_obj_slot < 0) {
                                if (whale_objs >= WHALE_CALL_BASE)
                                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                                whale_str_obj_slot = whale_objs++;
                            }
                            {
                                int mfm = fold_mark();
                                int mms = whale_str_obj_slot, mm;
                                /* In-loop materialisation reuse: when this store
                                   is the recognised park of a reuse loop, the
                                   heap object is built once (first trip) and
                                   reused - later trips only refresh the columns
                                   (plain L stores, already emitted) and repark
                                   the same reference. The ru mark tells them
                                   apart; the array store below stays (length
                                   semantics + rotating index). */
                                int ridx = -1;

                                if (whale_loop_depth > 0) {
                                    int hd = whale_loops[whale_loop_depth - 1].head_pos;

                                    if (hd >= 0 && hd <= len && whale_loop_reuse[hd].ok &&
                                        whale_loop_reuse[hd].arrpos == pos)
                                        ridx = whale_reuse_ridx(hd);
                                }
                                if (ridx >= 0)
                                    { wk(JS_WK_IF); wt('('); wt('!'); wt_arr("ru", ridx); wt(')'); wt('{'); }
                                /* One fused build instead of ObjNew plus a
                                   DefineNum per column. Every column of a
                                   frame-column literal is a plain double (a
                                   non-numeric field would have taken the
                                   mode-2 path), so the values can be staged
                                   and handed over in one call. Measured on
                                   `a[0] = {a:i, b:i+1}` in a loop: the
                                   per-field helpers were 146ms against 28ms
                                   for identical arithmetic with the object
                                   built once outside. */
                                {
                                    int mm2, allnum = 1, nf = 0;
                                    unsigned bm2 = 0;

                                    for (mm2 = 0; mm2 < whale_str_n; mm2++) {
                                        if (whale_str_vslot[mm2] >= 0 ||
                                            whale_col_struct[mm2] >= 0) {
                                            allnum = 0;
                                            break;
                                        }
                                        nf++;
                                    }
                                    if (allnum && nf > 0 && nf <= 32 && ridx < 0) {
                                        /* Build AND store in one call. Two
                                           helper calls per iteration is what
                                           the escape-into-array shape still
                                           paid: measured 100ms per 2M against
                                           node's 27, with the arithmetic at
                                           0ms. Not when the loop reuses one
                                           object (ridx >= 0): that build is
                                           meant to happen once. */
                                        int tk2 = whale_vserial++;
                                        int aslot = WHALE_OBJ_SLOT(ta);

                                        for (mm2 = 0; mm2 < nf; mm2++) {
                                            wt_id("_wb"); wt('['); wt_int(mm2); wt(']');
                                            wt('='); wt_col(whale_str_L[mm2]); wt(';');
                                            if (whale_col_bool[whale_str_L[mm2]])
                                                bm2 |= 1u << mm2;
                                        }
                                        wt_arr("v", tk2); wt('=');
                                        fold_inline(sp - 2); wt(';');
                                        fold_commit(mfm);
                                        /* a store can move the backing store,
                                           so the cached pointer must not be
                                           trusted afterwards */
                                        wt_arr("ai", aslot); wt('='); wt_int(0); wt(';');
                                        whale_emit_build_store(aslot, mms, nf,
                                                               whale_str_atoms, tk2, bm2);
                                        sp -= 3;
                                        break;
                                    }
                                    if (allnum && nf > 0 && nf <= 32) {
                                        int cfm;

                                        bm2 = 0;
                                        for (mm2 = 0; mm2 < nf; mm2++) {
                                            wt_id("_wb"); wt('['); wt_int(mm2); wt(']');
                                            wt('='); wt_col(whale_str_L[mm2]); wt(';');
                                            if (whale_col_bool[whale_str_L[mm2]])
                                                bm2 |= 1u << mm2;
                                        }
                                        fold_commit(mfm);
                                        whale_emit_build(mms, nf, whale_str_atoms, bm2);
                                        /* The reuse close is a statement like any
                                           other and has to be committed on its
                                           own: whale_emit_build commits its range,
                                           so anything pushed after it sits in the
                                           sink until some later commit - and if
                                           none comes, the `{` opened above never
                                           gets its `}`, which TinyCC reports as
                                           "cannot use local functions" at the
                                           next definition. */
                                        cfm = fold_mark();
                                        if (ridx >= 0) {
                                            wt_arr("ru", ridx); wt('='); wt_int(1); wt(';');
                                            wt('}');
                                        }
                                        fold_commit(cfm);
                                    } else {
                                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                                        wt_id("ctx"); wt(','); wt_int(mms); wt(')'); wt(')');
                                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                                        for (mm = 0; mm < whale_str_n; mm++) {
                                            /* set columns only - see the same guard at
                                               the define_field materialisation above */
                                            wk(JS_WK_IF); wt('('); wt_arr("sp", mm); wt(')'); wt('{');
                                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineNum");
                                            wt('('); wt_id("ctx"); wt(','); wt_int(mms); wt(',');
                                            wt_int(whale_str_atoms[mm]); wt(',');
                                            wt_col(whale_str_L[mm]); wt(')'); wt(')');
                                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                                            wt('}');
                                        }
                                        if (ridx >= 0) {
                                            wt_arr("ru", ridx); wt('='); wt_int(1); wt(';');
                                            wt('}');
                                        }
                                        fold_commit(mfm);
                                    }
                                }
                            }
                            mtc = WHALE_OBJ_T(whale_str_obj_slot);
                        }
                        if (!WHALE_IS_SLOT(mtc))
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        os = WHALE_OBJ_SLOT(ta);
                        tk = whale_vserial++;      /* the index, evaluated once */
                        {
                            int fm = fold_mark();

                            /* a store can move the backing store (the array
                               grows), so the cached pointer must not be
                               trusted afterwards */
                            wt_arr("ai", os); wt('='); wt_int(0); wt(';');
                            wt_arr("v", tk); wt('='); fold_inline(sp - 2); wt(';');
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrSetVal");
                            wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(',');
                            wt_arr("v", tk); wt(','); wt_int(WHALE_SLOT(mtc)); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(fm);
                        }
                        sp -= 3;
                        break;
                    }
                    os = WHALE_OBJ_SLOT(ta);
                    tk = whale_vserial++;      /* the index, evaluated once */
                    {
                        int fm = fold_mark();

                        /* A store can move the backing store (the array grows), so
                           the cached pointer must not be trusted afterwards.
                           Dropping the flag costs one re-resolve per store. */
                        wt_arr("ai", os); wt('='); wt_int(0); wt(';');
                        wt_arr("v", tk); wt('='); fold_inline(sp - 2); wt(';');
                        wk(JS_WK_IF); wt('('); wt('!');
                        if (tc == WHALE_T_BOOL) {
                            wt_id("JS_WhaleArrSetBool"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(os); wt(','); wt_arr("v", tk); wt(',');
                            wt('('); wk(JS_WK_INT); wt(')'); wt('(');
                            fold_inline(sp - 1); wt(')'); wt(')');
                        } else {
                            wt_id("JS_WhaleArrSetNum"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(os); wt(','); wt_arr("v", tk); wt(',');
                            fold_inline(sp - 1); wt(')');
                        }
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    sp -= 3;
                    break;
                }
                /* A value that is not a number - an object literal, a call
                   result, a string - stored into an array held in a plain slot.
                   The typed-array path below cannot carry it (its element is a
                   byte), so it goes through the same helper the recognised-array
                   arm uses: one call, the value read out of its own slot.

                   This is the shape a real script has: `pts[k] = makePoint(x, y)`
                   where `pts` came from a closure slot rather than a literal,
                   so it is not typed as an array. Without this the whole
                   function fell back - `realistic`'s top-level loop is exactly
                   that.

                   A frame-column struct is materialised into the shared object
                   slot first, the same way the recognised-array arm does it: its
                   columns are C variables of the layout that produced it, and
                   the helper takes a slot number, not columns. The pool that
                   names those columns is sized for an inlined factory in the
                   prologue, so the names are declared. */
                if (WHALE_IS_SLOT(ta) && whale_type_is_num(tb) &&
                    !whale_type_is_num(tc)) {
                    int os, tk;
                    int vtc = tc;

                    if (WHALE_IS_STRUCT(tc)) {
                        int mms, mm;

                        if (whale_str_obj_slot < 0) {
                            if (whale_objs >= WHALE_CALL_BASE)
                                { WHALE_STEP_INSTEAD_OF_BAILING(); }
                            whale_str_obj_slot = whale_objs++;
                        }
                        mms = whale_str_obj_slot;
                        {
                            int mfm = fold_mark();

                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew");
                            wt('('); wt_id("ctx"); wt(','); wt_int(mms); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            for (mm = 0; mm < whale_str_n; mm++) {
                                wk(JS_WK_IF); wt('('); wt_arr("sp", mm); wt(')'); wt('{');
                                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineNum");
                                wt('('); wt_id("ctx"); wt(','); wt_int(mms); wt(',');
                                wt_int(whale_str_atoms[mm]); wt(',');
                                wt_col(whale_str_L[mm]); wt(')'); wt(')');
                                wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                                wt('}');
                            }
                            fold_commit(mfm);
                        }
                        vtc = WHALE_OBJ_T(mms);
                    }
                    if (!WHALE_IS_SLOT(vtc))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    os = WHALE_SLOT(ta);
                    tk = whale_vserial++;
                    {
                        int fm = fold_mark();

                        /* The container is a plain slot, so its element cache
                           (ai/op/on) does not apply: the helper resolves the
                           array itself. */
                        wt_arr("v", tk); wt('='); fold_inline(sp - 2); wt(';');
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrSetVal");
                        wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(',');
                        wt_arr("v", tk); wt(','); wt_int(WHALE_SLOT(vtc)); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    sp -= 3;
                    break;
                }
                if (!WHALE_IS_SLOT(ta) || !whale_type_is_num(tb) ||
                    !whale_type_is_num(tc))
                    { whale_out_line = __LINE__; goto out; }
                os = WHALE_SLOT(ta);
                tk = whale_vserial++;      /* the index, evaluated once */
                {
                    int fm = fold_mark();

                    wk(JS_WK_IF); wt('('); wt('!'); wt_arr("oi", os); wt(')'); wt('{');
                    wt_arr("op", os); wt('='); wt('('); wk(JS_WK_UNSIGNED); wt_id("char"); wt('*'); wt(')');
                    wt_id("JS_WhaleTAU8Ptr"); wt('('); wt_id("ctx"); wt(','); wt_int(os); wt(','); wt('&'); wt_arr("on", os); wt(')'); wt(';');
                    wt_arr("oi", os); wt('='); wt_int(1); wt(';'); wt('}');
                    wk(JS_WK_DOUBLE); wt_slot("_t", tk); wt('='); fold_inline(sp - 2); wt(';');
                    wk(JS_WK_IF); wt('('); wt('('); wt('!'); wt_arr("op", os); wt(')'); wt_op(JS_OP_OR);
                    wt('('); wt_slot("_t", tk); wt_op(JS_OP_LT); wt_int(0); wt(')'); wt_op(JS_OP_OR);
                    wt('('); wt_slot("_t", tk); wt_op(JS_OP_GE); wt_arr("on", os); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_arr("op", os); wt('['); wt('('); wk(JS_WK_INT); wt(')'); wt_slot("_t", tk); wt(']'); wt('=');
                    wt('('); wk(JS_WK_UNSIGNED); wt_id("char"); wt(')'); wt('('); fold_inline(sp - 1); wt(')'); wt(';');
                    fold_commit(fm);
                }
                sp -= 3;
            }
            break;

        case OP_get_loc0: case OP_get_loc1: case OP_get_loc2: case OP_get_loc3:
        case OP_get_loc8:
        case OP_get_loc:
        /* The TDZ-checked read. The check can only fail before the declaration,
           where the interpreter throws and this code never runs, so the read is
           the ordinary one - and it has to share this arm rather than have its
           own, or a `let` loop counter misses the int-mirror read and loads the
           stale boxed local instead (measured: an infinite loop). */
        case OP_get_loc_check:
            {
                int idx = (op == OP_get_loc8) ? (int)pc[pos + 1] :
                          (op == OP_get_loc) ? (int)whale_get_u16(pc + pos + 1) :
                          (op == OP_get_loc_check) ? (int)whale_get_u16(pc + pos + 1) :
                          op - OP_get_loc0;
                t = (idx >= 0 && idx < var_count) ? cur[idx] : WHALE_T_UNKNOWN;
                if (t == WHALE_T_UNKNOWN)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (WHALE_IS_SLOT(t) || WHALE_IS_STRUCT(t)) {
                    /* An object - or a laid-out struct - is its slot number, which
                       the type already carries. Nothing to emit: the value is the
                       same in every copy, and a struct has no C variable to load
                       from. Only the numeric path needs folding. */
                    cur[var_count + sp] = (whale_ty_t)t;
                    sp++;
                    break;
                }                if (whale_loc_fn[idx] >= 0) {
                    /* This local holds a function this compilation can see
                       through. The read emits nothing: the callee is expanded
                       at its call site, so no C variable is needed.

                       That is only sound if every consumer of this type is a
                       call site. The pre-scan decides it for the whole body
                       (whale_loc_fn_call_only) and records the local only when
                       it holds - a declaration that is also used as a value is
                       built as an ordinary closure instead. The walk below is
                       the same test at the read site, kept as a check: it is
                       what the type's consumers rely on, so a body the pre-scan
                       accepted and this walk refuses must not silently emit a
                       type nothing can consume. */
                    int npos2 = pos + sz;

                    /* Only a call expands it. A store is NOT safe here even
                       though `var h = g; h()` looks like it should be: the
                       pre-scan records whale_loc_fn only for the local the
                       declaration's own store writes, so the copy's type is
                       T_FN while its local has no recorded callee. Reading it
                       back then takes the general path and loads a C variable
                       that was never emitted. Calls only; everything else -
                       stores, returns, arguments, fields - deopts.

                       "Is consumed by a call" is not "the next opcode is a
                       call": `call(k, 1)` reads the function first and then
                       pushes its arguments, so the bytecode is
                       `get_loc1; get_loc2; push_1; call2`. Requiring the
                       immediate next opcode to be the call refused that, and
                       every function containing a call to a local declaration
                       fell back to the interpreter - which is what the crash
                       above was masking. Walk the argument pushes instead and
                       require the call they lead to to take exactly that many
                       arguments. The pushed values land above the function, so
                       its stack slot - and with it whale_slot_fn[] - is still
                       the one the call site reads. */
                    {
                        int nargs = 0, qpos = npos2, ok = 0;

                        while (qpos < len) {
                            int qop = (int)pc[qpos];
                            int qsz = whale_op_size_of(qop);

                            if (qsz <= 0)
                                break;
                            /* the call this read is the target of: argc has to
                               match the arguments pushed since the read */
                            if (qop >= OP_call0 && qop <= OP_call3) {
                                ok = (qop - OP_call0 == nargs);
                                break;
                            }
                            if (qop == OP_call) {
                                ok = ((int)whale_get_u16(pc + qpos + 1) == nargs);
                                break;
                            }
                            if (!whale_fn_arg_push(qop))
                                break;      /* something else may consume it */
                            nargs++;
                            qpos += qsz;
                        }
                        if (!ok)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    }
                    cur[var_count + sp] = WHALE_T_FN;
                    whale_slot_fn[sp] = whale_loc_fn[idx];
                    sp++;
                    break;
                }
                {
                    int fm = fold_mark();
                    int li = 0;

                    /* Int-region mirror read: inside the loop a mirrored
                       local runs on I<idx> (a C int, zero conversion). A
                       pending expression, if any, is itself an int
                       expression (mirror stores wrap `(int)`), so inlining
                       it keeps int meaning. Outside the loop the exit edge
                       has boxed the mirror back, so L<idx> is current.
                       The value is int32 by construction: type I32, which
                       makes every bitwise consumer take the short form. */
                    if (whale_int_ok && idx >= 0 && idx < WHALE_JIT_MAX_SLOTS &&
                        whale_int_mirror[idx] && whale_int_in &&
                        whale_lmem) {
                        if (whale_lmem[idx].live)
                            fold_inline_expr(&whale_lmem[idx].expr);
                        else
                            wt_slot("I", idx);
                        fold_set(sp, fm, 0);
                        /* IBIT, not I32: a mirror read is a bare int (the
                           variable itself, or an `(int)`-wrapped pending
                           expression), so bitwise consumers skip every cast. */
                        cur[var_count + sp] = WHALE_T_IBIT;
                        sp++;
                        break;
                    }
                    local_inline(idx);
                    /* Invariance of a local read: a constant local inlines as
                       its literal (invariant); a still-pending expression keeps
                       whatever it was when the local was stored; an already
                       materialised local is a variable read, invariant only if
                       the loop body never writes it. Decided before fold_set:
                       a long pending expression materialises inside, and the
                       hoist decision needs the value already in place. */
                    if (idx >= 0 && idx < WHALE_JIT_MAX_SLOTS) {
                        if (whale_lo_c[idx])
                            li = 1;
                        else if (whale_lmem[idx].live)
                            li = whale_lmem[idx].expr.inv;
                        else if (whale_local_invariant(idx))
                            li = 1;
                    }
                    fold_set(sp, fm, li);
                }
                cur[var_count + sp] = (whale_ty_t)t;
                sp++;
            }
            break;
        /* ---- lexical declarations (TDZ) ---------------------------------------
           Entering a `let`/`const` scope writes an "uninitialized" sentinel into
           the slot, and reads/writes of it then check for that sentinel. The
           marker is emitted for every function that declares anything with
           `let` or `const`, including a declaration nothing ever reads - so
           without these arms every ES2015+ function in the world fell back to
           the interpreter at its first bytecode instruction (measured 4.6x: 415
           vs 90 ns/call).

           The sentinel is the engine's JS_UNINITIALIZED, which no compiled value
           can be: the JIT holds doubles, booleans, objects, arrays and parked
           JSValues. So a marked slot is simply not live yet, and the generator's
           own invariant - a TDZ slot is only read after the declaration that
           initialises it, because a read before that throws - makes the check
           unnecessary on every path this code can reach. Writing the marker is
           all that is needed, and the slot is typed UNKNOWN so a read that does
           reach here bails instead of reading a stale number. */
        case OP_set_loc_uninitialized:
            {
                int idx = (int)whale_get_u16(pc + pos + 1);

                if (idx < 0 || idx >= var_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                local_forget(idx);
                cur[idx] = WHALE_T_UNKNOWN;
                whale_lo_c[idx] = 0;
            }
            break;

        case OP_put_loc0: case OP_put_loc1: case OP_put_loc2: case OP_put_loc3:
        case OP_put_loc8:
        case OP_put_loc:
        /* The TDZ-checked store. Same lowering as put_loc: the check it adds can
           only fail on a path this generator cannot reach (a read before the
           declaration throws, so the interpreter never runs such a path
           compiled). put_loc_check_init is the `this`/class-field form. */
        case OP_put_loc_check:
        case OP_put_loc_check_init:
            {
                int idx = (op == OP_put_loc8) ? (int)pc[pos + 1] :
                          (op == OP_put_loc) ? (int)whale_get_u16(pc + pos + 1) :
                          (op == OP_put_loc_check || op == OP_put_loc_check_init)
                              ? (int)whale_get_u16(pc + pos + 1) :
                          op - OP_put_loc0;
                int fm;

                t = cur[var_count + sp - 1];
                if (t == WHALE_T_UNKNOWN || idx < 0 || idx >= var_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_dbg_env("WHALE_MEM_TRACE"))
                    fprintf(stderr, "[put_loc] L%d t=%d is_struct=%d is_slot=%d\n",
                            idx, t, WHALE_IS_STRUCT(t), WHALE_IS_SLOT(t));
                /* An object that arrived from elsewhere - a call's result, or an
                   inlined body's return - gets a layout too, provided nothing in
                   this function can change its property table behind our back. The
                   conservative form of that: the function contains no call at all.
                   Objects that do not qualify keep the shape-cache path, which is
                   the "fall back to the map" this is allowed to do.

                   Which function created the object is deliberately not part of the
                   test: what was observed is what its fields are, and the
                   observation is keyed by the access sites.

                   The safety condition is "nothing after this point can change the
                   object's property table", and the only thing that can is a call -
                   a callee may add, delete or reorder properties. So the test is
                   whether any call remains after this instruction, not whether the
                   function has one at all: `run()` calls `make()` once at the top
                   and then loops without calling anything, which is exactly the
                   shape worth laying out. */
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[fill] pos=%d t=%d strn=%d calln=%d sites=%d mono=%d\n",
                            pos, t, whale_str_n, whale_call_n, whale_field_sites_n,
                            whale_sites_freq(whale_field_sites, whale_field_sites_n));
                if (!whale_dbg_env("WHALE_NO_UNBOX") && whale_str_n == 0 &&
                    !(WHALE_IS_OBJ(t) && whale_str_fresh == WHALE_OBJ_SLOT(t)) &&
                    !(WHALE_IS_SLOT(t) && whale_slot_this[WHALE_SLOT(t)]) &&
                    (whale_call_n == 0 || pos > whale_call_pos[whale_call_n - 1]) &&
                    (WHALE_IS_OBJ(t) || WHALE_IS_VAL(t)) && !whale_generic_mode &&
                    whale_sites_freq(whale_field_sites, whale_field_sites_n)) {
                    int fn = whale_layout_from_sites(whale_field_sites,
                                                     whale_field_sites_n,
                                                     whale_str_atoms,
                                                     WHALE_ATOM_MAX,
                                                     info->prefer_gcc ? 0 : 40);
                    int slot = WHALE_SLOT(t);

                    if (fn > 0) {
                        int k, pfm = fold_mark();
                        /* One cache pair PER COLUMN, not one shared by all of
                           them. A pair is keyed by the property's shape (or, for
                           a struct, by the struct itself), so a single pair can
                           only ever cache the last field read: with five columns
                           every trip re-scanned the column map five times. This
                           fill sits inside a render loop, so that was five helper
                           calls and five linear scans per node. */
                        int fc0 = whale_fields;
                        /* The fill's own range of the pool. It used to start at
                           0 unconditionally, which was only safe while the pool
                           was reserved for two literals and the fill ran first;
                           a function that builds literals and also fills an
                           object from a call can reach the fill after the
                           literals, and then its columns overlapped theirs
                           (`C2 undeclared` once the pool was sized exactly). */
                        int fbase = whale_pool_next;

                        if (fc0 + fn > WHALE_FIELD_CACHE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        if (fbase + fn > whale_col_declared)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        whale_fields += fn;
                        whale_slot_register(slot, fbase, fn, whale_str_atoms);
                        for (k = 0; k < fn; k++) {
                            /* Read each field once, into its column. The object
                               itself is left alone - these are what the accesses
                               below use. A fill proves every column it reads,
                               so note them all for the presence-flag dedup. */
                            wt_col(whale_str_L[fbase + k]); wt('=');
                            wt_id("JS_WhaleObjFieldNum");
                            wt('('); wt_id("ctx"); wt(','); wt_int(slot); wt(',');
                            wt_int(whale_str_atoms[k]); wt(',');
                            wt('&'); wt_arr("fs", fc0 + k); wt(',');
                            wt('&'); wt_arr("fp", fc0 + k); wt(',');
                            wt_id("deopt"); wt(')'); wt(';');
                            wt_arr("sp", fbase + k); wt('='); wt_int(1); wt(';');
                        }
                        fold_commit(pfm);
                        for (k = 0; k < fn; k++)
                            whale_sp_note(fbase + k);
                        whale_str_n = fn;
                        whale_str_slot = slot;
                        local_forget(idx);
                        cur[idx] = WHALE_STRUCT_T(slot);
                        whale_lo_c[idx] = 0;
                        sp--;
                        break;
                    }
                }
                if (WHALE_IS_STRUCT(t)) {
                    /* A struct local carries the type and nothing else: the layout
                       columns (_ws.sv / _ws.sp) are the storage, so there is no C
                       variable and no object slot.

                       This has to be tested *before* WHALE_IS_SLOT, which
                       deliberately does not include structs. Placed inside that
                       branch it is unreachable - and then the deferred-store path
                       emits `L0 = ( )`, because a struct has no expression to
                       inline. */
                    if (loc_slot[idx] < 0)
                        loc_slot[idx] = WHALE_SLOT(t);
                    local_forget(idx);
                    cur[idx] = WHALE_STRUCT_T(loc_slot[idx]);
                    whale_lo_c[idx] = 0;
                    sp--;
                    break;
                }
                if (WHALE_IS_SLOT(t)) {
                    /* The value *is* a slot number, so this store is a type
                       change and nothing else - no deferred store and no fold
                       slot. It can put a different array in the slot, so drop
                       any cached buffer pointer.

                       A local that ever holds one of these gets one slot of its
                       own, because otherwise two assignments produce different
                       slot numbers, meet at the loop head as different types and
                       merge to UNKNOWN - which bails the whole function out. The
                       copy costs one dup per assignment; what it buys is that
                       the type of the variable never changes shape. */
                    int fm;
                    int src = WHALE_SLOT(t);

                    if (WHALE_IS_ARR(t)) {
                        /* A packed array keeps its own type rather than becoming
                           a plain slot value: the element access ops require it,
                           and unlike an object there is no second reading of the
                           same variable that could disagree with this one. */
                        fm = fold_mark();
                        if (whale_has_array) { wt_arr("oi", src); wt('='); wt_int(0); wt(';'); }
                        fold_commit(fm);
                        local_forget(idx);
                        cur[idx] = (whale_ty_t)t;
                        whale_lo_c[idx] = 0;
                        sp--;
                        break;
                    }
                    if (WHALE_IS_OBJ(t)) {
                        /* A typed array keeps its type for the same reason: the
                           element access ops resolve it through JS_WhaleTAU8Ptr,
                           and unifying it to a plain VAL made `flags[k]` on a
                           Uint8Array local take the step path - which cost sieve
                           its fused count loop (60ms -> 346ms) and the readback
                           test its typed-array arm. A plain object still unifies
                           to VAL below (the field-cache path expects that). */
                        fm = fold_mark();
                        if (whale_has_array) { wt_arr("oi", src); wt('='); wt_int(0); wt(';'); }
                        fold_commit(fm);
                        local_forget(idx);
                        cur[idx] = (whale_ty_t)t;
                        whale_lo_c[idx] = 0;
                        sp--;
                        break;
                    }
                    if (WHALE_IS_STRUCT(t)) {
                        /* A struct is not a value at all - it is frame variables
                           (_ws.sv / _ws.sp), and the local only carries the type.
                           Nothing to emit, and nothing to unify either: there is
                           one layout per function, so every assignment names the
                           same slot. Emitting the local here is what produced
                           `L0 = ( ( ) )` - an empty expression, because a struct
                           has no C variable to read. */
                        local_forget(idx);
                        cur[idx] = (whale_ty_t)t;
                        whale_lo_c[idx] = 0;
                        sp--;
                        break;
                    }
                    {
                        if (loc_slot[idx] < 0) {
                            if (whale_objs >= WHALE_CALL_BASE)
                                { WHALE_STEP_INSTEAD_OF_BAILING(); }
                            loc_slot[idx] = whale_objs++;
                        }
                        if (src != loc_slot[idx]) {
                            fm = fold_mark();
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy"); wt('(');
                            wt_id("ctx"); wt(','); wt_int(src); wt(','); wt_int(loc_slot[idx]); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(fm);
                        }
                        /* The fresh-struct window names a *slot*, and this store
                           makes the same object reachable under another one. A
                           copy duplicates the JSValue, not the columns, so _sdp
                           still points at the right storage - carry the window
                           over, otherwise every read through the local falls
                           back to a column-scanning helper.

                           Only when the value really came from this window: the
                           window is cleared at calls and labels, but slot numbers
                           are reused, so a plain equality on the number is not
                           an identity test. The source type must also be the
                           object type the window was opened for. */
                        if (whale_str_fresh == src && WHALE_IS_OBJ(t))
                            whale_str_fresh = loc_slot[idx];
                        t = WHALE_VAL_T(loc_slot[idx]);
                        src = loc_slot[idx];
                    }
                    fm = fold_mark();
                    if (whale_has_array) { wt_arr("oi", src); wt('='); wt_int(0); wt(';'); }
                    fold_commit(fm);
                    local_forget(idx);
                    cur[idx] = (whale_ty_t)t;
                    whale_lo_c[idx] = 0;
                    /* No fver bump: assigning an object only swaps which heap
                       object the local names. No property table changed - no
                       field was added, removed, or reordered - so every cached
                       value pointer stays valid. The bump used to sit here
                       unconditionally, and a loop-carried object local (the
                       Redux `st`, reassigned from a call every iteration) then
                       re-resolved every field on every trip for nothing. A
                       store *through* the object (put_field/define_field on a
                       heap object, or a call that may do either) still bumps -
                       see those sites. */
                    sp--;
                    break;
                }
                /* Defer the store: the value stays an expression until it is
                   read, or until the basic block ends. */
                local_forget(idx);
                fm = fold_mark();
                /* Int-region mirror store: the pending expression must read
                   as an int inside the loop (mirror reads inline it or load
                   I<idx>), so wrap the value in `(int)` here. The value is
                   int32 by recognition (int bitwise producer), so the cast
                   is exact - and the materialise path below stores the same
                   wrapped expression into I<idx>. Non-mirrors are untouched. */
                if (whale_int_ok && idx >= 0 && idx < WHALE_JIT_MAX_SLOTS &&
                    whale_int_mirror[idx] && whale_int_in) {
                    wt('('); wk(JS_WK_INT); wt(')');
                    wt('('); fold_inline(sp - 1); wt(')');
                    local_set(idx, fm, whale_vexpr[sp - 1].inv);
                    /* IBIT: the pending expression is `(int)(...)`, a bare
                       int - mirror reads inline it with zero conversion. */
                    cur[idx] = WHALE_T_IBIT;
                    whale_lo_c[idx] = 0;
                    sp--;
                    break;
                }
                fold_inline(sp - 1);
                local_set(idx, fm, whale_vexpr[sp - 1].inv);
                /* A local is a C double (`L<idx>`) or, in the int region, a
                   C int (`I<idx>`). IBIT means "this expression is already a
                   bare int", which is true of the pending expression but NOT
                   of the variable it gets materialised into: storing it and
                   reading it back gave `(double)((L0) ^ (int)(long long)(x))`
                   - a double operand to `^`, which TinyCC rejects and gcc
                   calls "invalid operands to binary ^". I32 is the honest
                   type: it casts, and the cast is a no-op on an int
                   expression. The mirror branch above keeps IBIT because
                   there the variable really is an int. */
                cur[idx] = (t == WHALE_T_IBIT) ? WHALE_T_I32 : (whale_ty_t)t;
                whale_lo_c[idx] = 0;
                sp--;
            }
            break;
        /* set_loc* is put_loc with n_push=1: the value is stored *and* left on
           the stack, so `sp` deliberately does not move. */
        case OP_set_loc0: case OP_set_loc1: case OP_set_loc2: case OP_set_loc3:
        case OP_set_loc8:
        case OP_set_loc:
            {
                int idx = (op == OP_set_loc8) ? (int)pc[pos + 1] :
                          (op == OP_set_loc) ? (int)whale_get_u16(pc + pos + 1) :
                          op - OP_set_loc0;
                int fm;

                t = cur[var_count + sp - 1];
                if (t == WHALE_T_UNKNOWN || idx < 0 || idx >= var_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (WHALE_IS_STRUCT(t)) {
                    /* See put_loc: a struct local carries the type and nothing
                       else - the layout columns are the storage. The value stays
                       on the stack, which is what set_loc is for. */
                    if (loc_slot[idx] < 0)
                        loc_slot[idx] = WHALE_SLOT(t);
                    local_forget(idx);
                    cur[idx] = WHALE_STRUCT_T(loc_slot[idx]);
                    whale_lo_c[idx] = 0;
                    break;
                }
                if (WHALE_IS_ARR(t)) {
                    /* An array keeps its own type - see the note in put_loc. */
                    local_forget(idx);
                    fm = fold_mark();
                    if (whale_has_array) { wt_arr("oi", WHALE_SLOT(t)); wt('='); wt_int(0); wt(';'); }
                    fold_commit(fm);
                    cur[idx] = (whale_ty_t)t;
                    whale_lo_c[idx] = 0;
                    break;
                }
                if (WHALE_IS_SLOT(t)) {
                    /* The same slot unification put_loc does, and for the same
                       reason: without it this assignment leaves a slot number in
                       the variable that the next one will not match, and the two
                       meet at a jump target as different types. The value also
                       stays on the stack, so both places have to name the same
                       slot. */
                    int src = WHALE_SLOT(t);

                    if (loc_slot[idx] < 0) {
                        if (whale_objs >= WHALE_CALL_BASE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        loc_slot[idx] = whale_objs++;
                    }
                    if (src != loc_slot[idx]) {
                        fm = fold_mark();
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(src); wt(','); wt_int(loc_slot[idx]); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    local_forget(idx);
                    cur[idx] = WHALE_VAL_T(loc_slot[idx]);
                    cur[var_count + sp - 1] = WHALE_VAL_T(loc_slot[idx]);
                    whale_lo_c[idx] = 0;
                    /* No fver bump here either - same reason as put_loc above:
                       only the identity in the local changed, no property
                       table. */
                    break;
                }
                /* Int-region mirror store: same as put_loc above - the value
                   is int32 by recognition, so `(int)(...)` is exact, and the
                   local keeps a bare int pending expression. */
                if (whale_int_ok && idx >= 0 && idx < WHALE_JIT_MAX_SLOTS &&
                    whale_int_mirror[idx] && whale_int_in) {
                    local_forget(idx);
                    fm = fold_mark();
                    wt('('); wk(JS_WK_INT); wt(')');
                    wt('('); fold_inline(sp - 1); wt(')');
                    local_set(idx, fm, whale_vexpr[sp - 1].inv);
                    cur[idx] = WHALE_T_IBIT;
                    cur[var_count + sp - 1] = WHALE_T_IBIT;
                    whale_lo_c[idx] = 0;
                    /* The slot's tokens are the statement just emitted; a
                       later consumer must read I<idx> instead of replaying
                       it (see the L<idx> rewrite below). */
                    if (sp - 1 >= 0 && sp - 1 < WHALE_STACK_SLOTS &&
                        !whale_lmem[idx].live && !whale_vmat[sp - 1]) {
                        int rm = fold_mark();

                        wt_slot("I", idx);
                        fold_set(sp - 1, rm, 0);
                    }
                    break;
                }
                local_forget(idx);
                fm = fold_mark();
                fold_inline(sp - 1);
                local_set(idx, fm, whale_vexpr[sp - 1].inv);
                /* Same as put_loc above: the local is a C double, so an IBIT
                   value stored into it is no longer a bare int. */
                cur[idx] = (t == WHALE_T_IBIT) ? WHALE_T_I32 : (whale_ty_t)t;
                whale_lo_c[idx] = 0;
                /* A set_loc leaves the value on the stack *and* records it as
                   the local's pending expression. Both describe the same value,
                   so a later read of this stack slot can name L<idx> instead of
                   re-emitting the tokens - which is what the fused compare
                   needs (`var v = <expr>; if (v < lo)`: without this the whole
                   `<expr>` appears twice). */
                if (sp - 1 >= 0 && sp - 1 < WHALE_STACK_SLOTS) {
                    whale_slot_local[sp - 1] = idx;
                    whale_slot_local_off[sp - 1] = whale_vexpr[sp - 1].off;
                    whale_slot_local_len[sp - 1] = whale_vexpr[sp - 1].len;
                }
                /* When local_set materialised the range (it was too long to
                   defer, or hot enough to want a variable), the local now holds
                   the value and the stack slot's tokens are a *copy* of the
                   statement that just ran. Any later consumer that inlines them
                   recomputes the whole chain: bitops' `acc = acc ^ (v << 3)`
                   followed by `acc = acc | (v >> 1)` inlined the previous xor
                   again, and each `set_loc` re-expanded the one before it.
                   Rewrite the slot's range to the variable it now lives in, so
                   the next consumer reads `L<idx>` - one load, no replay. */
                if (sp - 1 >= 0 && sp - 1 < WHALE_STACK_SLOTS &&
                    !whale_lmem[idx].live && !whale_vmat[sp - 1]) {
                    int rm = fold_mark();

                    wt_slot("L", idx);
                    fold_set(sp - 1, rm, 0);
                    /* The slot now names the double variable, so it is no
                       longer a bare int: leaving IBIT here emitted
                       `(double)((L0) ^ (int)(long long)(x))` - a double
                       operand to `^`, which TinyCompiler rejects and gcc
                       calls "invalid operands to binary ^". */
                    if (cur[var_count + sp - 1] == WHALE_T_IBIT)
                        cur[var_count + sp - 1] = WHALE_T_I32;
                }
                /* sp unchanged */
            }
            break;
        /* add_loc is the fused `L += x` the parser emits for compound
           assignment to a local. */
        case OP_add_loc:
            {
                int idx = (int)pc[pos + 1];
                int fm;

                t = cur[var_count + sp - 1];
                if (t == WHALE_T_UNKNOWN || idx < 0 || idx >= var_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (WHALE_IS_VAL(cur[idx]) && WHALE_IS_VAL(t)) {
                    /* `s += "x"` - compound assignment on opaque values. The
                        general binop runs on the parked slots and the result
                        lands back in the local's own slot, so the slot
                        identity - and with it the jump-target merge - is
                        unchanged. This is what kept stringcat from compiling. */
                    fm = fold_mark();
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleBinopVal");
                    wt('('); wt_id("ctx"); wt(','); wt_int(OP_add); wt(',');
                    wt_int(WHALE_VAL_SLOT(cur[idx])); wt(',');
                    wt_int(WHALE_VAL_SLOT(t)); wt(',');
                    wt_int(WHALE_VAL_SLOT(cur[idx])); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    sp--;
                    break;
                }
                if (!whale_type_is_num(cur[idx]) || !whale_type_is_num(t)) {
                    /* One side is a parked value and the other is a double local.
                       `for (const v of arr) s += v` is the shape: the iterator
                       hands back a JSValue, `s` lives in the double domain.

                       Storing the sum back as a parked value would turn `s` from
                       NUM into VAL, and the loop head's snapshot says NUM - the
                       back edge then conflicts and the whole function is refused.
                       So the sum comes back as a double and nothing is parked; a
                       result that is not a number (`s += "x"` with s a number)
                       deopts, and the interpreter answers.

                       Only add is handled here: that is what add_loc is, and the
                       other compound operators have their own opcodes. */
                    if ((WHALE_IS_VAL(cur[idx]) && whale_type_is_num(t)) ||
                        (whale_type_is_num(cur[idx]) && WHALE_IS_VAL(t))) {
                        int _va = WHALE_IS_VAL(cur[idx]);
                        int _nm = whale_vserial++;

                        /* The double side has to be a real variable before the
                           call: fold_materialize emits a statement of its own,
                           which cannot land inside an argument list. */
                        if (_va)
                            fold_materialize(sp - 1);
                        else
                            local_materialize(idx);
                        fm = fold_mark();
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleBinopValNumD");
                        wt('('); wt_id("ctx"); wt(','); wt_int(OP_add); wt(',');
                        wt_int(_va ? WHALE_VAL_SLOT(cur[idx]) : WHALE_VAL_SLOT(t));
                        wt(',');
                        if (_va)
                            fold_inline(sp - 1);
                        else
                            local_inline(idx);
                        wt(','); wt_int(_va ? 0 : 1); wt(',');
                        wt('&'); wt_arr("v", _nm); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        whale_vname[sp - 1] = _nm;
                        whale_vmat[sp - 1] = 1;
                        whale_vexpr[sp - 1].inv = 0;
                        cur[var_count + sp - 1] = WHALE_T_NUM;
                        t = WHALE_T_NUM;
                    } else {
                        WHALE_STEP_INSTEAD_OF_BAILING();
                    }
                }
                /* Folds to one expression as well. The left operand is the
                   current value, which may itself still be pending, so that is
                   written out first - before the new range is marked. */
                local_materialize(idx);
                fm = fold_mark();
                wt_slot("L", idx); wt('+'); fold_inline(sp - 1);
                /* The expression names L<idx>, a loop-carried variable: never
                   invariant, whatever the right operand is. */
                local_set(idx, fm, 0);
                cur[idx] = WHALE_T_NUM;
                whale_lo_c[idx] = 0;
                sp--;
            }
            break;
        case OP_get_loc0_loc1:
            if (var_count < 2 || cur[0] == WHALE_T_UNKNOWN || cur[1] == WHALE_T_UNKNOWN)
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            {
                int fm = fold_mark();
                int li0 = 0, li1 = 0;

                local_inline(0);
                if (whale_lo_c[0])
                    li0 = 1;
                else if (whale_lmem[0].live)
                    li0 = whale_lmem[0].expr.inv;
                else if (whale_local_invariant(0))
                    li0 = 1;
                fold_set(sp, fm, li0);
                fm = fold_mark();
                local_inline(1);
                if (whale_lo_c[1])
                    li1 = 1;
                else if (whale_lmem[1].live)
                    li1 = whale_lmem[1].expr.inv;
                else if (whale_local_invariant(1))
                    li1 = 1;
                fold_set(sp + 1, fm, li1);
            }
            /* A fused two-local read on an int-mirrored local pushes a bare
               int (the mirror name I<d>, or the `(int)`-wrapped pending
               expression) - see the single-load mirror branch. Reporting the
               local's stored type instead would hand the following bitwise op
               a NUM operand even though it is reading I<d>, so `a | i` fell
               into the double path and emitted an `(int)(long long)` cast plus
               a double temp per iteration - exactly the conversions the mirror
               exists to remove. A constant local inlines as a literal, not the
               mirror, so it keeps its own type. */
            cur[var_count + sp] = (!whale_lo_c[0] && whale_int_ok &&
                                   whale_int_in && whale_int_mirror[0])
                                  ? WHALE_T_IBIT : cur[0];
            cur[var_count + sp + 1] = (!whale_lo_c[1] && whale_int_ok &&
                                       whale_int_in && whale_int_mirror[1])
                                      ? WHALE_T_IBIT : cur[1];
            sp += 2;
            break;
        case OP_get_arg0: case OP_get_arg1: case OP_get_arg2: case OP_get_arg3:
        case OP_get_arg:
            {
                int idx = (op == OP_get_arg) ? (int)whale_get_u16(pc + pos + 1) : op - OP_get_arg0;
                int fm;

                if (idx < 0 || idx >= arg_count)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (arg_obj_slot[idx] >= 0) {
                    /* This argument travels parked in its slot: as an array
                       when the body indexes it, otherwise as an opaque value. */
                    cur[var_count + sp] = args_arr[idx]
                        ? WHALE_ARR_T(arg_obj_slot[idx])
                        : WHALE_VAL_T(arg_obj_slot[idx]);
                    whale_vmat[sp] = 1;
                    sp++;
                    break;
                }
                fm = fold_mark();
                wt_slot("A", idx);
                fold_set(sp, fm, 1);   /* arguments never change */
                cur[var_count + sp] = WHALE_T_NUM;
                sp++;
            }
            break;

        /* closure reference: accepted only when it turns out to be this very
           function at run time, i.e. a direct self-recursive reference */
        case OP_get_var_ref0: case OP_get_var_ref1: case OP_get_var_ref2: case OP_get_var_ref3:
        case OP_get_var_ref:
        case OP_get_var_ref_check:
            {
                int idx = (op == OP_get_var_ref || op == OP_get_var_ref_check)
                    ? (int)whale_get_u16(pc + pos + 1)
                    : op - OP_get_var_ref0;
                /* OP_get_var_ref_check is the same read plus a TDZ test: the
                   interpreter throws ReferenceError when the cell still holds
                   the uninitialised marker. It was the single most common bail
                   in the report (44 of 157, always at pos 0), because the
                   parser emits it for every captured `let`/`const` that is read
                   - so any function touching one lost the JIT entirely.

                   The read itself is already lowered below. What the check
                   needs is a branch: an uninitialised cell is a tag the numeric
                   path would reject anyway (it is not int, not float64), so the
                   existing `else { deopt }` arm would silently produce the
                   wrong answer - the interpreter throws, this would deopt and
                   let the interpreter run the frame, which does throw. That is
                   the same observable result, but it costs a full interpreted
                   re-run of the frame for something that is a hard error.

                   So the check is emitted: when the cell is not a number, the
                   interpreter's own helper produces the exception and the frame
                   returns it. The result is a throw at the same point, with the
                   same message, without re-running the frame. */
                int is_check = (op == OP_get_var_ref_check);
                /* (idx bound checked below, after the call-target test) */
                if (idx < 0 || idx >= WHALE_VR_MAX)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                /* A slot used as a call target is checked once at the entry to
                   be this very function (self-recursion). A slot used as an
                   array, an object or a method receiver is a value the numeric
                   domain cannot hold, so it takes the parked route below. Any
                   other use is an enclosing closure's variable, read here as a
                   number. */
                if (whale_dbg_env("WHALE_VR_DBG"))
                    fprintf(stderr, "[vr] pos=%d idx=%d arr=%d meth=%d fld=%d store=%d feeds=%d\n",
                            pos, idx, whale_feeds_array_use(pc, len, pos, sz),
                            whale_feeds_method_call(pc, len, pos + sz),
                            whale_next_is_field_read(pc, len, pos, sz),
                            whale_feeds_field_store(pc, len, pos, sz),
                            whale_var_ref_feeds_call(pc, len, pos, sz));
                /* A slot the body writes cannot use a value parked at entry:
                   the park happened before the write. Fetch the cell at the
                   point of the read instead (one helper call, correct value). */
                int vr_written = var_ref_written[idx];
                if (vr_written && (whale_feeds_array_use(pc, len, pos, sz) ||
                    whale_feeds_method_call(pc, len, pos + sz) ||
                    whale_next_is_field_read(pc, len, pos, sz) ||
                    whale_feeds_field_store(pc, len, pos, sz) ||
                    whale_consumes_value_at(pc, len, pos + sz) == 1 ||
                    (whale_var_ref_feeds_call(pc, len, pos, sz) &&
                     !whale_assume_self))) {
                    int fslot;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fslot = whale_objs++;
                    {
                        int ffm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefGetObj");
                        wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                        wt_int(idx); wt(','); wt_int(fslot); wt(')'); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(ffm);
                    }
                    whale_gen_pure = 0;
                    cur[var_count + sp] = WHALE_VAL_T(fslot);
                    sp++;
                    break;
                }
                if (whale_feeds_array_use(pc, len, pos, sz) ||
                    whale_feeds_method_call(pc, len, pos + sz) ||
                    whale_next_is_field_read(pc, len, pos, sz) ||
                    whale_feeds_field_store(pc, len, pos, sz) ||
                    whale_consumes_value_at(pc, len, pos + sz) == 1) {
                    int slot = whale_vr_slot[idx];

                    /* The prologue fetched this cell because the scan pass
                       marked it, so the slot exists; a negative one means the
                       two passes disagreed and refusing is the safe answer. */
                    if (slot < 0)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    whale_gen_pure = 0;
                    cur[var_count + sp] = WHALE_VAL_T(slot);
                    sp++;
                    break;
                }
                if (!whale_var_ref_feeds_call(pc, len, pos, sz)) {
                    int nm = whale_vserial++;
                    int fm = 0;

                    /* The result now depends on something other than the
                        arguments - the captured state - so the engine must not
                        memoise this function. Without this a counter closure
                        returns the first answer for ever. */
                    whale_gen_pure = 0;

                    /* Through the storage cell (fetched once in the prologue):
                       a tag-checked load, no helper. `n = n + 1` in a compiled
                       closure loop costs a load, an add and a store. */
                    fm = fold_mark();
                    if (is_check) {
                        /* uninitialised is not a number: let the engine raise
                           the ReferenceError the interpreter would. deopt = 2
                           means "an exception is pending, hand it back and do
                           not re-run the frame" - the same channel a host call
                           that threw uses. */
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefCheck");
                        wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                        wt_int(idx); wt(')'); wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(2); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                        fm = fold_mark();
                    }
                    wk(JS_WK_IF); wt('('); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(8); wt(')'); wt('{');
                    wt_arr("v", nm); wt('='); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT); wt_id("float64"); wt(';');
                    wt('}'); wk(JS_WK_ELSE); wk(JS_WK_IF); wt('('); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_EQ); wt_int(0); wt(')'); wt('{');
                    wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
                    wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT);
                    wt_id("int32"); wt(';');
                    wt('}'); wk(JS_WK_ELSE); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    whale_vname[sp] = nm;
                    whale_vmat[sp] = 1;
                    whale_vexpr[sp].inv = 0;   /* captured state: not invariant */
                    /* The read is a tag check, and a cell this program stored a
                       comparison result into holds a JS boolean (tag 1). The
                       check refuses it and the frame deopts to the interpreter,
                       which reads the cell correctly - the same answer, at the
                       price of one interpreted re-run. Typing the value here
                       cannot be decided statically: the writer may be another
                       function, so a reader has no way to know what the cell
                       holds. */
                    cur[var_count + sp] = WHALE_T_NUM;
                    sp++;
                    break;
                }
                if (!whale_assume_self) {
                    /* The other reading of the same bytecode: the slot holds an
                       enclosing closure's value. It is parked once in the
                       enclosing closure's value. It is parked once in the
                       prologue (see the whale_vr_slot section) - the captured
                       value cannot change during this call, the same fact the
                       entry's self-check relies on - so every read here just
                       pushes the parked reference.

                       And if the parked value is a bytecode function - the
                       React shape, a component calling a helper - the call can
                       be expanded inline behind an identity guard: WHALE_T_VRFN
                       tells the call site to emit the guard plus the inlined
                       body. Resolution happens once, here, at compile time. */
                    int slot = whale_vr_slot[idx];
                    int whale_vr_is_self = 0;
                    void *whale_vr_fn_probe = NULL;

                    if (vr_written)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }   /* handled above */
                    if (slot < 0)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    /* A closure slot holding this very function is the recursive
                       self-call, and it has to become WHALE_T_SELF rather than
                       VRFN or a parked value. VRFN sends the call site to the
                       inliner, which cannot expand a body that calls itself; a
                       parked value takes the engine-call route and loses the
                       numeric result type, which then makes the enclosing
                       `return` bail. Either way fib compiled nothing and ran on
                       the interpreter. Comparing byte_code is exact - it is the
                       same buffer the running frame executes. */
                    whale_gen_pure = 0;   /* depends on captured state */
                    /* The VRFN encoding packs this index into a type byte, so it
                       only exists for the first WHALE_VRFN_MAX slots. Above
                       that the value still travels - as a parked VAL reference -
                       and calls through it take the general path; the function
                       stays compiled either way, which is the point. */
                    /* Resolve the slot once, here, so both the cached and the
                       fresh branch agree on whether this is the self-reference.
                       `is_self` comes from JS_WhaleVarRefFuncInfo, which compares
                       the function object in the slot with the one being
                       compiled - exact, and independent of any cache state. */
                    if (JS_WhaleVarRefFuncInfo(ctx, idx, &whale_vr_fn_probe,
                                               &whale_vr_info[idx]))
                        whale_vr_is_self = whale_vr_info[idx].is_self;
                    if (idx < WHALE_VRFN_MAX && whale_vr_fn[idx] &&
                        !whale_vr_is_self) {
                        /* resolved on an earlier read: the call site expands
                           this inline behind the identity guard. Note cur[idx]
                           is NOT set - the var_ref index and the local index
                           are different spaces, and writing here polluted a
                           local's type (step's `i` came out as a function). */
                        cur[var_count + sp] = WHALE_VRFN_T(idx);
                    } else {
                        void *fn = whale_vr_fn_probe;

                        /* A self-reference must stay WHALE_T_SELF. The closure
                           slot holding `fib` inside `fib` resolves here too, and
                           marking it VRFN sent the call site into the inliner -
                           which cannot expand a recursive body, so it refused at
                           the first branch and the whole function fell back to
                           the interpreter: every self-recursive perftest case was
                           compiling nothing. SELF is the path that already
                           exists for exactly this shape. */
                        if (idx < WHALE_VRFN_MAX && whale_vr_inline_on() &&
                            !whale_vr_is_self &&
                            whale_vr_info[idx].is_normal &&
                            whale_vr_info[idx].var_count == 0 &&
                            whale_vr_info[idx].arg_count <= 4) {
                            int gi = JS_WhaleVrExpectAdd(ctx, fn);

                            if (gi >= 0) {
                                whale_vr_fn[idx] = fn;
                                /* the guard's argument. Leaving this at -1 made
                                   JS_WhaleVarRefIsFn answer 0 unconditionally,
                                   so the compiled body deopted on every entry
                                   and retired after eight tries - compiled, and
                                   exactly as slow as the interpreter. */
                                whale_vr_expect_slot[idx] = gi;
                                cur[var_count + sp] = WHALE_VRFN_T(idx);
                                sp++;
                                break;
                            }
                        }
                        /* A closure slot holding this very function is the
                           recursive self-call. It must be WHALE_T_SELF, not a
                           parked value: SELF is what routes the call back into
                           the compiled core, while a VAL call goes through the
                           engine, loses the numeric result type, and made the
                           enclosing `return` bail - fib never compiled. */
                        if (whale_vr_is_self) {
                            cur[var_count + sp] = WHALE_T_SELF;
                            whale_vmat[sp] = 1;
                            whale_vexpr[sp].inv = 0;
                        } else {
                            cur[var_count + sp] = WHALE_VAL_T(slot);
                        }
                    }
                    sp++;
                    break;
                }
                (void)idx;
                cur[var_count + sp] = WHALE_T_SELF;
                /* SELF has no value expression: mark the slot materialised so
                   a later use can never inline whatever was recorded there
                   before (the slot is only ever consumed as a call target) -
                   and clear whatever invariance that record had. */
                whale_vmat[sp] = 1;
                whale_vexpr[sp].inv = 0;
                sp++;
            }
            break;

        /* A parameter assignment. The parameter is a compiled local, A<idx>,
           so a numeric store is one assignment; a non-numeric value is refused
           here rather than at run time.

           When the body also builds an `arguments` object the store has to
           reach the frame slot as well - that object aliases arg_buf - and
           that is a helper call, because writing a JSValue is refcounting, not
           an assignment. It happens once per store site, not per iteration of
           anything, so the call is affordable where refusing the function was
           not. */
        case OP_put_arg0: case OP_put_arg1: case OP_put_arg2: case OP_put_arg3:
        case OP_set_arg0: case OP_set_arg1: case OP_set_arg2: case OP_set_arg3:
        case OP_put_arg: case OP_set_arg:
            {
                int is_set = (op == OP_set_arg ||
                              (op >= OP_set_arg0 && op <= OP_set_arg3));
                int ai = (op == OP_put_arg || op == OP_set_arg)
                             ? (int)whale_get_u16(pc + pos + 1)
                             : (int)((op - OP_put_arg0) & 3);
                int fm;

                if (ai < 0 || ai >= arg_count || sp < 1)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (arg_obj_slot[ai] >= 0) {
                    /* The parameter travels parked (an object, or anything the
                       numeric path cannot carry), so the store goes into that
                       slot: a number is boxed, a parked value is copied. */
                    int tv = cur[var_count + sp - 1];
                    int fm2 = fold_mark();

                    if (whale_type_is_num(tv)) {
                        wk(JS_WK_IF); wt('('); wt('!');
                        if (tv == WHALE_T_BOOL) {
                            wt_id("JS_WhaleObjSlotBool"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(arg_obj_slot[ai]); wt(','); wt('('); wk(JS_WK_INT); wt(')');
                            wt('('); fold_inline(sp - 1); wt(')'); wt(')');
                        } else {
                            wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(arg_obj_slot[ai]); wt(','); fold_inline(sp - 1); wt(')');
                        }
                        wt(')'); wt('{');
                        wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    } else if (WHALE_IS_SLOT(tv)) {
                        if (WHALE_SLOT(tv) != arg_obj_slot[ai]) {
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjSlotCopy");
                            wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(tv)); wt(',');
                            wt_int(arg_obj_slot[ai]); wt(')'); wt(')'); wt('{');
                            wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        }
                    } else {
                        WHALE_STEP_INSTEAD_OF_BAILING();
                    }
                    fold_commit(fm2);
                    if (!is_set)
                        sp--;
                    break;
                }
                /* A<idx> is a C double, so only a number can be stored there. */
                if (!whale_type_is_num(cur[var_count + sp - 1]))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                fm = fold_mark();
                /* A body that builds an `arguments` object can read the frame's
                   argument slot, so the store has to land there too - a
                   refcounted write, hence the helper. It is one call per store
                   *site*, not per iteration, and it keeps the compiled result
                   identical to the interpreter's. Without an `arguments` object
                   nothing can observe the slot and the local alone is correct. */
                if (whale_uses_arguments) {
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArgSetNum");
                    wt('('); wt_id("ctx"); wt(','); wt_int(ai); wt(',');
                    fold_inline(sp - 1); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                }
                wt_slot("A", ai); wt('='); fold_inline(sp - 1); wt(';');
                if (is_set) {
                    /* set_arg leaves the value on the stack as well, so it gets a
                       name of its own: a later read must see the value that was
                       stored, not a re-evaluation of the expression. It goes in
                       the same mark/commit range as the store itself - emitting
                       it after fold_commit left the assignment in the sink, and
                       the slot then read a variable that had never been written
                       (`function s1(x) { x = x + 1; return x; }` returned 1e-311
                       garbage instead of 6). */
                    int nm = whale_vserial++;

                    wt_arr("v", nm); wt('='); wt_slot("A", ai); wt(';');
                    whale_vname[sp - 1] = nm;
                    whale_vmat[sp - 1] = 1;
                } else {
                    sp--;
                }
                fold_commit(fm);
            }
            break;

        /* writing an enclosing closure's variable */
        case OP_put_var_ref0: case OP_put_var_ref1: case OP_put_var_ref2: case OP_put_var_ref3:
        case OP_put_var_ref:
        case OP_put_var_ref_check:
            {
                int idx = (op == OP_put_var_ref || op == OP_put_var_ref_check)
                              ? (int)whale_get_u16(pc + pos + 1)
                              : op - OP_put_var_ref0;
                int is_check = (op == OP_put_var_ref_check);
                int tv = cur[var_count + sp - 1];
                int fm;

                if (idx < 0 || idx >= WHALE_VR_MAX)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (!whale_type_is_num(tv) && !WHALE_IS_SLOT(tv))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                whale_gen_pure = 0;   /* writes captured state */
                /* OP_put_var_ref_check is the same store with a TDZ test in
                   front: the interpreter throws ReferenceError when the cell
                   still holds the uninitialised marker. It is the form a
                   module-level `let` compiles to - `t += i` at top level is a
                   captured binding - so with no arm here every top-level
                   script bailed on this one opcode (28 of the 28 remaining
                   bails in the census). The test goes through the same helper
                   the checked read uses; deopt = 2 hands the pending exception
                   back without re-running the frame. */
                fm = fold_mark();
                if (is_check) {
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefCheck");
                    wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                    wt_int(idx); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(2); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    fm = fold_mark();
                }
                if (whale_type_is_num(tv)) {
                    /* Through the storage cell: the old value is known to be a
                       number (anything else deopted on the read that produced
                       it, and the initial undefined deopts the first write
                       too), so overwriting it needs no JS_FreeValue. One
                       tag-checked store, no helper call.

                       A comparison result is a boolean to JS, not the number
                       0/1 the double domain carries: it is stored with the
                       bool tag, and the read path's tag check has to accept
                       that tag as well or the next read deopts. */
                    wk(JS_WK_IF); wt('('); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(8);
                    wt_op(JS_OP_AND); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(0);
                    if (tv == WHALE_T_BOOL) {
                        wt_op(JS_OP_AND); wt_slot("_p", idx);
                        wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(1);
                    }
                    wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT);
                    if (tv == WHALE_T_BOOL) {
                        wt_id("int32"); wt('='); wt('('); wk(JS_WK_INT); wt(')'); wt('(');
                        fold_inline(sp - 1); wt(')'); wt(';');
                        wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(1); wt(';');
                    } else {
                        wt_id("float64"); wt('='); fold_inline(sp - 1); wt(';');
                        wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
                    }
                } else {
                    /* A parked value: the cell takes a JSValue and the read
                       path tag-checks it, so a boxed number stored this way
                       still reads back as one. `t += h(20)` is this shape -
                       the call's result is parked, the add goes through the
                       value path and the sum is a VAL, not a double. */
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefSetVal");
                    wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                    wt_int(idx); wt(','); wt_int(WHALE_SLOT(tv)); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                }
                fold_commit(fm);
                sp--;
            }
            break;

        /* Writing an enclosing closure's variable while KEEPING the value on the
           stack - `set_` rather than `put_`.

           The kept value is why this needs its own arm: `put_var_ref` is only
           ever fed a number on the way in, but `var c = makeCounter()` compiles
           to `get_var_ref0; call0; set_var_ref1` and what stays on the stack is
           a function, which the next opcode uses as its callee. With no arm for
           `set_var_ref*` the value kept whatever the read had typed it - a
           number for a fresh slot - so the call refused the function it was
           handed and the whole script fell back to the interpreter. */
        case OP_set_var_ref0: case OP_set_var_ref1: case OP_set_var_ref2:
        case OP_set_var_ref3: case OP_set_var_ref:
            {
                int idx = (op == OP_set_var_ref) ? (int)whale_get_u16(pc + pos + 1)
                                                 : op - OP_set_var_ref0;
                int tv = cur[var_count + sp - 1];
                int fm;

                if (idx < 0 || idx >= WHALE_VR_MAX)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                whale_gen_pure = 0;   /* writes captured state */
                fm = fold_mark();
                /* A function literal (`push_const; fclosure`) is a real
                   JSFunction held by constant-pool index, not a slot. It has to
                   become a slot before it can be stored in a closure cell - and
                   `var c = function...` then `c(...)` is exactly the shape that
                   makes this path reachable. JS_WhaleCpoolSlot is the same
                   helper the call fallback uses to turn this type into a slot. */
                if (tv == WHALE_T_FN) {
                    int fs;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fs = whale_objs++;
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCpoolSlot"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(whale_slot_fn[sp - 1]); wt(',');
                    wt_int(fs); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    tv = WHALE_VAL_T(fs);
                    cur[var_count + sp - 1] = tv;
                }
                if (whale_type_is_num(tv)) {
                    /* The number case stays a tag-checked store with no helper,
                       exactly like put_var_ref above: the old value is known to
                       be a number, so overwriting it frees nothing.

                       A comparison result is a JS boolean, not the number the
                       double domain carries: it is written with the bool tag,
                       so the cell says `true`/`false` to JS. A reader's tag
                       check refuses that tag and deopts to the interpreter,
                       which reads it correctly - the alternative (storing 0/1
                       as a float64) is a wrong answer visible to `typeof`. */
                    wk(JS_WK_IF); wt('('); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(8);
                    wt_op(JS_OP_AND); wt_slot("_p", idx);
                    wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(0);
                    if (tv == WHALE_T_BOOL) {
                        wt_op(JS_OP_AND); wt_slot("_p", idx);
                        wt_op(JS_OP_ARROW); wt_id("tag"); wt_op(JS_OP_NE); wt_int(1);
                    }
                    wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("u"); wt_op(JS_OP_DOT);
                    if (tv == WHALE_T_BOOL) {
                        wt_id("int32"); wt('='); wt('('); wk(JS_WK_INT); wt(')'); wt('(');
                        fold_inline(sp - 1); wt(')'); wt(';');
                        wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(1); wt(';');
                    } else {
                        wt_id("float64"); wt('='); fold_inline(sp - 1); wt(';');
                        wt_slot("_p", idx); wt_op(JS_OP_ARROW); wt_id("tag"); wt('='); wt_int(8); wt(';');
                    }
                } else if (WHALE_IS_SLOT(tv)) {
                    /* Anything else: the engine copies it out of its slot, so the
                       reference count is released where it lives. The stack entry
                       keeps its type, which is what makes it usable as a callee. */
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefSetVal");
                    wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                    wt_int(idx); wt(','); wt_int(WHALE_SLOT(tv)); wt(')'); wt(')'); wt('{');
                    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                } else {
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                }
                fold_commit(fm);
                /* the value stays on the stack, already typed - sp is unchanged */
            }
            break;

        /* A global read. The value is fetched through a helper that also checks
           it is a number, because the generated code cannot deal with anything
           else - a non-number bails out (deopt) and the interpreter runs the
           frame instead, which is exactly what the entry unboxing does for
           arguments. */
        case OP_get_var:
        case OP_get_var_undef:
            {
                int atom = (int)whale_get_u32(pc + pos + 1);
                int fm = fold_mark();


                /* Reading a global makes the result depend on something other
                   than the arguments, so the engine must not memoise this
                   function. */
                whale_gen_pure = 0;
                if (whale_dbg_env("WHALE_JIT_DUMP"))
                    fprintf(stderr, "[getvar] pos=%d sz=%d atom=%d feeds_call=%d\n",
                            pos, sz, atom, whale_feeds_call_as_callee(pc, len, pos, sz));
                /* The typed-array constructor has a dedicated lowering that needs
                   the constructor parked as an OBJ slot, not as an opaque VAL:
                   `new Uint8Array(n)` is `get_var Uint8Array; dup; push n;
                   call_constructor`, so the callee walk answers 1 here and the
                   VAL branch below would shadow the lowering entirely - the
                   function still compiled, but through the general constructor
                   path, which is a helper call plus a slot copy per allocation
                   (sieve 79 -> 393ms). Checked first, and only when the walk
                   would have said yes anyway. */
                if (JS_WhaleGlobalIsU8Ctor(ctx, atom) &&
                    whale_feeds_call_as_callee(pc, len, pos, sz)) {
                    int slot = whale_objs++;
                    int nm;

                    if (slot >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    nm = whale_vserial++;
                    wk(JS_WK_IF); wt('('); wt('!');
                    wt_id("JS_WhaleGetGlobalObj"); wt('('); wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt_int(slot); wt(')');
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    whale_vname[sp] = nm;
                    whale_vmat[sp] = 1;   /* marks the fold slot dead; unused for objects */
                    whale_vexpr[sp].inv = 0;
                    cur[var_count + sp] = WHALE_OBJ_T(slot);
                    sp++;
                    break;
                }
                if (whale_feeds_call_as_callee(pc, len, pos, sz)) {
                    /* The value is about to be called, so it has to travel as
                       the JSValue it is. A slot is the only way the generated
                       code can hold something that is not a number. A wrong
                       guess here costs the optimisation, never correctness:
                       nothing but a call accepts WHALE_T_VAL. */
                    int slot = whale_objs++;
                    int fm2;

                    if (slot >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fm2 = fold_mark();
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleGetGlobalObj"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt_int(slot); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm2);
                    cur[var_count + sp] = WHALE_VAL_T(slot);
                    sp++;
                    break;
                }
                if (JS_WhaleGlobalIsU8Ctor(ctx, atom)) {
                    /* `new Uint8Array(...)` needs the constructor itself kept.
                       Judged here, while emitting, so the slot's identity is a
                       single compile-time fact - see the WHALE_OBJ_T note. */
                    int slot = whale_objs++;
                    int nm;

                    if (slot >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    nm = whale_vserial++;
                    wk(JS_WK_IF); wt('('); wt('!');
                    wt_id("JS_WhaleGetGlobalObj"); wt('('); wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt_int(slot); wt(')');
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    whale_vname[sp] = nm;
                    whale_vmat[sp] = 1;   /* marks the fold slot dead; unused for objects */
                    whale_vexpr[sp].inv = 0;
                    cur[var_count + sp] = WHALE_OBJ_T(slot);
                    sp++;
                    break;
                }
                {
                    int nm = whale_vserial++;   /* fresh name, never reused */
                    wk(JS_WK_IF); wt('('); wt('!');
                    wt_id("JS_WhaleGetGlobalNum"); wt('('); wt_id("ctx"); wt(','); wt_int(atom); wt(','); wt('&'); wt_arr("v", nm); wt(')');
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(fm);
                    /* the helper wrote straight into the slot, so it is a real
                       variable now rather than a folded expression - and a
                       memory read, so never invariant */
                    whale_vname[sp] = nm;
                    whale_vmat[sp] = 1;
                    whale_vexpr[sp].inv = 0;
                }
                cur[var_count + sp] = WHALE_T_NUM;
                sp++;
            }
            break;

        /* method call: [... receiver, method, arg1..argN ]. `arr.push(x)` and
           `parts.join(",")` - the whole Array.prototype surface a front-end
           loop touches. The receiver and the method park in their own slots
           and the call runs as one engine entry with the receiver as `this`;
           the result follows the same drop-or-park rule as a plain call.
           tail_call_method is the same instruction - the bytecode drops the
           frame right after, which is exactly what this emit does anyway. */
        case OP_call_method:
        case OP_tail_call_method:
            {
                int argc = (int)whale_get_u16(pc + pos + 1);
                int sp_new = sp - 2 - argc;
                int k, fm, ret_slot, nxt = pos + sz;

                if (sp_new < 0 || argc + 2 > WHALE_CALL_SLOTS)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                /* every operand has to be parkable */
                for (k = 0; k < argc + 2; k++) {
                    int tk = cur[var_count + sp_new + k];

                    if (!whale_type_is_num(tk) && !WHALE_IS_SLOT(tk))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                }
                if (nxt < len && (int)pc[nxt] == OP_drop) {
                    ret_slot = -1;
                } else {
                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    ret_slot = whale_objs++;
                }
                fm = fold_mark();
                /* Layout: args at CALL_BASE..CALL_BASE+argc-1, the receiver at
                   CALL_BASE+argc and the method at CALL_BASE+argc+1 - that is
                   what the helper's (func_slot, this_slot, argc, arg_base)
                   arguments below name. Copying the stack in order
                   (`cur[sp_new+k]` -> `CALL_BASE+k`) only agrees with it when
                   argc is 0: for `o.f(k)` it put the argument in the method's
                   slot, the method in the receiver's and the receiver in arg 0,
                   so the callee was a number and the call threw
                   `TypeError: not a function`. It stayed invisible because
                   every such function also deopted on its first call and the
                   interpreter then answered correctly - the error only showed
                   up once it ran long enough to be compiled before the deopt. */
                for (k = 0; k < argc + 2; k++) {
                    int tk = cur[var_count + sp_new + k];
                    int dst = (k == 0) ? WHALE_CALL_BASE + argc
                            : (k == 1) ? WHALE_CALL_BASE + argc + 1
                            : WHALE_CALL_BASE + (k - 2);

                    wk(JS_WK_IF); wt('('); wt('!');
                    if (whale_type_is_num(tk)) {
                        if (tk == WHALE_T_BOOL) {
                            wt_id("JS_WhaleObjSlotBool"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(dst); wt(','); wt('('); wk(JS_WK_INT); wt(')');
                            wt('('); fold_inline(sp_new + k); wt(')'); wt(')');
                        } else {
                            wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(dst); wt(',');
                            fold_inline(sp_new + k); wt(')');
                        }
                    } else {
                        wt_id("JS_WhaleObjSlotCopy"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_SLOT(tk)); wt(',');
                        wt_int(dst); wt(')');
                    }
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                }
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCallMethodValue");
                wt('('); wt_id("ctx"); wt(','); wt_int(WHALE_CALL_BASE + argc + 1); wt(',');
                wt_int(WHALE_CALL_BASE + argc); wt(','); wt_int(argc); wt(',');
                wt_int(WHALE_CALL_BASE); wt(','); wt_int(ret_slot); wt(')'); wt(')');
                /* `arr.push(x)` inside a try throws the same way a plain call
                   does, so it needs the same routing - see the OP_call site. */
                wt('{');
                whale_emit_pending_exception(handler);
                wt('}');
                fold_commit(fm);
                cur[var_count + sp_new] = (ret_slot < 0)
                    ? (uint8_t)WHALE_T_UNKNOWN : WHALE_VAL_T(ret_slot);
                sp = sp_new + 1;
                /* A tail call's result IS the function's result: the bytecode
                   drops the frame right after the call, so there is no
                   `return` opcode to emit it. Without this the generated body
                   fell through to whatever followed the call - `return
                   this.s.slice(start, this.i)` inside a loop ran the loop's
                   `this.i++` and went round again, answering null for every
                   call after the first. The result is parked (a method call
                   always returns an opaque value here), so it leaves through
                   ret_obj like every other object return. */
                if (op == OP_tail_call_method) {
                    if (ret_slot < 0 || whale_ret_obj || ret_is_bool != -1)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fm = fold_mark();
                    whale_comma_close();
                    wt('*'); wt_id("ret_obj"); wt('='); wt_id("JS_WhaleObjGet"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(ret_slot); wt(')'); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    whale_ret_obj = 1;
                    unreachable = 1;
                }
            }
            break;

        /* self-recursive call
           tail_call is the same instruction shape - `[callee, args...]` - with
           the extra promise that the call's result is the function's result
           (the bytecode drops the frame right after, `n_pop=1 n_push=0`).
           Lowering it as an ordinary call and then returning the value gives
           identical semantics; the only thing lost is the interpreter's tail
           position, which the JIT never had (the compiled frame stays on the C
           stack either way). It was 15 of the 157 bails in the report, always
           as a function's last statement - a very common shape. */
        case OP_call0: case OP_call1: case OP_call2: case OP_call3:
        case OP_call:
        case OP_tail_call:
            {
                int is_tail = (op == OP_tail_call);
                int argc = (op == OP_call || is_tail)
                    ? (int)whale_get_u16(pc + pos + 1) : op - OP_call0;
                int func_slot = sp - 1 - argc;
                int k, fm;

                if (func_slot < 0)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                /* A closure-slot call target resolved at compile time: expand
                    the callee inline behind an identity guard - the slot must
                    still hold the exact function this code was compiled
                    against. One pointer compare per call replaces the whole
                    engine-call chain. */
                if (WHALE_IS_VRFN(cur[var_count + func_slot]) && !whale_inline_nested) {
                    int vidx = WHALE_VRFN_IDX(cur[var_count + func_slot]);
                    int rtype, saved_nested = whale_inline_nested;
                    int guard_ok = 1;

                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];

                        if (!whale_type_is_num(tk) && !WHALE_IS_SLOT(tk))
                            guard_ok = 0;
                    }
                    if (guard_ok) {
                        /* Same-shape factory first: `st = setField(st, v)` is not
                           a body to expand but a store to emit - one field-cache
                           write of the changed column into the source object,
                           no StructNew, no call, no copy. The probe decides;
                           a 0 falls through to the normal body-inline path. */
                        const uint8_t *cpc = whale_vr_info[vidx].byte_code;
                        int clen = whale_vr_info[vidx].byte_code_len, cpos;
                        int csz;

                        fm = fold_mark();   /* the stray argument tokens start here */
                        if (whale_fields < WHALE_FIELD_CACHE &&
                            whale_fuse_probe(&whale_vr_info[vidx], cpc, clen,
                                             cur, var_count, sp, argc, vidx)) {
                            if (whale_dbg_env("WHALE_JIT_DUMP"))
                                fprintf(stderr, "[vr-fuse] pos=%d argc=%d src=%d upd_col=%d\n",
                                        pos, argc, whale_fuse_srcslot,
                                        whale_fuse_atoms[whale_fuse_upd]);
                            whale_fuse_emit(&sp, cur, var_count, func_slot, fm,
                                            vidx, whale_vr_expect_slot[vidx],
                                            &whale_fields);
                            break;
                        }
                        /* The callee's own field names, in definition order -
                           its object literal is built as a real struct with
                           these columns (the same thing the scan pass does
                           for a whole function). */
                        whale_inline_str_n = 0;
                        for (cpos = 0; cpos < clen; ) {
                            int cop = cpc[cpos];

                            csz = whale_op_size_of(cop);
                            if (csz <= 0 || cpos + csz > clen)
                                break;
                            if (cop == OP_define_field &&
                                whale_inline_str_n < WHALE_ATOM_MAX)
                                whale_inline_str_atoms[whale_inline_str_n++] =
                                    (int)whale_get_u32(cpc + cpos + 1);
                            cpos += csz;
                        }
                        fm = fold_mark();   /* the stray argument tokens start here */
                        /* Frame-column inlining of a factory is NOT enabled: the
                           column indices it computes are the callee's, while the
                           store/read arms below address the caller's layout, so
                           the second field of a multi-field literal lands in the
                           wrong column (`{a:v, b:v+1}` read back b=1). Fixing it
                           needs a column remap per inlined body, not just a flag.
                           Until then the body inlines into a real heap struct -
                           still no engine call - which is correct and keeps the
                           render loop compiled (vnode_build entries 1 -> 20901). */
                        /* Frame-column inlining of a factory: the callee's
                           object literal becomes this function's layout, so
                           `var v = make(i); v.a = x` costs no allocation and the
                           reads are plain column loads. The columns are named
                           L<var_count + k> by both sides (whale_str_L is
                           var_count-based and the inliner uses the same base),
                           and the caller must have no layout of its own yet -
                           which is exactly what whale_inline_body's `inline_cols`
                           checks. */
                        whale_inline_cols_ok = 1;
                        whale_inline_nested = 1;
                        rtype = whale_inline_body(&whale_vr_info[vidx], cur,
                                                  var_count, stack_size, sp - argc);
                        whale_inline_nested = saved_nested;
                        whale_inline_cols_ok = 0;
                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[vr-inline] pos=%d argc=%d rtype=%d clen=%d\n",
                                    pos, argc, rtype, whale_vr_info[vidx].byte_code_len);
                        if (rtype < 0) {
                            /* the inliner refused this callee: its statements
                               died with the body's buffer, so the truncate only
                               drops the stray argument tokens. Re-type the
                               callee as the plain parked value and take the
                               general path. */
                            JS_WhaleTokSinkTruncate(fm); whale_comma_open = 0;
                            cur[var_count + func_slot] =
                                WHALE_VAL_T(whale_vr_slot[vidx]);
                        } else {
                            /* the guard can only be committed once the body is
                               known to inline - a committed statement cannot be
                               taken back on refusal - and it has to precede
                               the body in the output, so: guard first, then
                               the buffered body. */
                            int gfm = fold_mark();

                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefIsFn");
                            wt('('); wt_id("ctx"); wt(','); wt_id("var_refs"); wt(',');
                            wt_int(vidx); wt(','); wt_int(whale_vr_expect_slot[vidx]); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(gfm);
                            whale_inline_out_append();
                            /* The body left its result in its own top slot
                               (above the arguments). Publish it where the call
                               would have left it: the callee slot. Copying only
                               the type would leave that slot pointing at the
                               stale callee expression - which is how `s += inc(i)`
                               read the callee instead of the result once the
                               function was recompiled. */
                            {
                                int r = whale_inline_result;

                                if (r >= 0 && r != func_slot) {
                                    if (rtype == WHALE_T_NUM || rtype == WHALE_T_BOOL ||
                                        rtype == WHALE_T_I32 || rtype == WHALE_T_IBIT) {
                                        whale_vexpr[func_slot] = whale_vexpr[r];
                                        whale_vmat[func_slot] = whale_vmat[r];
                                        whale_vname[func_slot] = whale_vname[r];
                                    } else {
                                        /* An object/slot result has no fold
                                           expression: it is read through its
                                           slot number, never inlined. Clearing
                                           the record is required (a stale
                                           expression from the callee slot would
                                           be emitted), but it must stay
                                           "not materialised" - vmat is the
                                           "there is a variable to load" flag,
                                           and marking it with no name emitted
                                           `v-1`. */
                                        fold_forget(func_slot);
                                    }
                                }
                            }
                            cur[var_count + func_slot] = (whale_ty_t)rtype;
                            sp = func_slot + 1;
                            break;
                        }
                    } else {
                        cur[var_count + func_slot] =
                            WHALE_VAL_T(whale_vr_slot[vidx]);
                    }
                }
                if (cur[var_count + func_slot] == WHALE_T_FN && !whale_inline_nested) {
                    /* A callee this compilation can see through: expand it in
                       place instead of crossing into the engine. */
                    JSWhaleFuncInfo ci;

                    if (JS_WhaleCpoolFuncInfo(ctx, info->cpool, whale_slot_fn[func_slot], &ci)) {
                        int rtype, saved_nested = whale_inline_nested;

                        whale_inline_nested = 1;
                        for (k = 0; k < argc; k++) {
                            int tk = cur[var_count + sp - argc + k];

                            if (!whale_type_is_num(tk) && !WHALE_IS_SLOT(tk)) {
                                whale_inline_nested = saved_nested;
                                goto whale_call_fallback;
                            }
                        }
                        fm = fold_mark();
                        rtype = whale_inline_body(&ci, cur, var_count, stack_size,
                                                  sp - argc);
                        whale_inline_nested = saved_nested;
                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[inline] pos=%d argc=%d rtype=%d clen=%d (num=%d slot=%d obj=%d)\n",
                                    pos, argc, rtype, ci.byte_code_len, rtype == WHALE_T_NUM,
                                    WHALE_IS_SLOT(rtype), WHALE_IS_OBJ(rtype));
                        if (rtype < 0) {
                            /* the inliner could not expand this callee - it has
                               locals, or holds something the inliner does not
                               handle. Throw away whatever it managed to emit and
                               take the general call path instead of abandoning the
                               whole function. */
                            JS_WhaleTokSinkTruncate(fm); whale_comma_open = 0;
                            goto whale_call_fallback;
                        }
                        /* the body committed into its own buffer; appending it
                           here replaces the fold_commit that used to re-copy the
                           whole workspace range - body tokens twice, plus stray
                           argument expressions the parser cannot take. */
                        whale_inline_out_append();
                        /* publish the body's result into the callee slot - see
                           the closure-slot call site for why the type alone is
                           not enough */
                        {
                            int r = whale_inline_result;

                            /* Only a numeric result has a fold expression to
                               copy. An object result names a slot - there is no
                               expression, and copying one anyway published the
                               previous slot's empty buffer as `_wsv[n] = ( )`,
                               which TinyCC rejects ("identifier expected"). */
                            if (r >= 0 && r != func_slot &&
                                (rtype == WHALE_T_NUM || rtype == WHALE_T_BOOL ||
                                 rtype == WHALE_T_I32 || rtype == WHALE_T_IBIT)) {
                                whale_vexpr[func_slot] = whale_vexpr[r];
                                whale_vmat[func_slot] = whale_vmat[r];
                                whale_vname[func_slot] = whale_vname[r];
                            } else if (r >= 0 && r != func_slot) {
                                fold_forget(func_slot);
                            }
                        }
                        cur[var_count + func_slot] = (whale_ty_t)rtype;
                        sp = func_slot + 1;
                        break;
                    }
                }
                /* Inlining did not apply: the callee has locals, holds something
                   the inliner does not handle, or takes an argument that is not a
                   number or a slot. Abandoning the function here is what kept
                   immutable_update and vnode_build out of the JIT entirely. The
                   constant pool entry is a real JSFunction, so the general call
                   path below can take it - move it into a slot and re-type this
                   entry so that path accepts it. */
            whale_call_fallback:
                if (cur[var_count + func_slot] == WHALE_T_FN) {
                    int fs;

                    if (whale_objs >= WHALE_CALL_BASE)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fs = whale_objs++;
                    {
                        int fm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCpoolSlot"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(whale_slot_fn[func_slot]); wt(',');
                        wt_int(fs); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(fm);
                    }
                    cur[var_count + func_slot] = WHALE_VAL_T(fs);
                }
                /* A laid-out object used as an argument has to become a real
                   JSValue before anything else looks at the arguments: both routes
                   through this instruction - the general call and the
                   self-recursion one - hand the operands to a compiled body, and a
                   body outside this compilation sees a heap object with a shape,
                   not the caller's frame columns.

                   Putting this inside the general-call branch covered only half the
                   cases: the self-recursion path then refused the struct argument
                   with its own bare "every argument must be a number" test, which is
                   what kept immutable_update out. */
                if (whale_str_n > 0) {
                    fm = fold_mark();
                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];
                        int ms, m;

                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[mat-arg] pos=%d k=%d tk=%d struct=%d strn=%d\n",
                                    pos, k, tk, WHALE_IS_STRUCT(tk), whale_str_n);
                        if (!WHALE_IS_STRUCT(tk))
                            continue;
                        if (whale_dbg_env("WHALE_JIT_DUMP"))
                            fprintf(stderr, "[mat-arg] objs=%d callbase=%d\n",
                                    whale_objs, WHALE_CALL_BASE);
                        if (whale_str_obj_slot < 0) {
                            if (whale_objs >= WHALE_CALL_BASE)
                                { WHALE_STEP_INSTEAD_OF_BAILING(); }
                            whale_str_obj_slot = whale_objs++;
                        }
                        ms = whale_str_obj_slot;
                        wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjNew"); wt('(');
                        wt_id("ctx"); wt(','); wt_int(ms); wt(')'); wt(')');
                        wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        for (m = 0; m < whale_str_n; m++) {
                            /* Only the columns this object actually set. The
                               layout is the union of every field site in the
                               function, so it routinely reserves names this
                               literal never assigns (`v.p.id` puts `id` in the
                               layout, but `v` itself has no `id`). Writing all
                               of them cost one helper call per reserved column
                               per iteration, and - worse - defined properties
                               that should not exist: the value was the column's
                               zero. The presence flag is the same one the read
                               path trusts. */
                            wk(JS_WK_IF); wt('('); wt_arr("sp", m); wt(')'); wt('{');
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleObjDefineNum");
                            wt('('); wt_id("ctx"); wt(','); wt_int(ms); wt(',');
                            wt_int(whale_str_atoms[m]); wt(',');
                            wt_col(whale_str_L[m]); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            wt('}');
                        }
                        cur[var_count + sp - argc + k] = WHALE_OBJ_T(ms);
                    }
                    fold_commit(fm);
                }
                /* A self-call whose arguments are all numbers takes the self-recursion
                   path below: arguments into a double array, straight into the compiled
                   core. One that passes a parked object cannot - a double array has no
                   room for it - so those go through the general route, which now also
                   covers calling this function's own entry. */
                whale_call_obj_arg = 0;
                for (k = 0; k < argc; k++) {
                    int tk0 = cur[var_count + sp - argc + k];

                    if (!whale_type_is_num(tk0))
                        whale_call_obj_arg = 1;
                }
                if (cur[var_count + func_slot] != WHALE_T_SELF || whale_call_obj_arg) {
                    /* Not this function, so it is a host call - a DOM write, a
                       logging call. Compile it as a single call into the engine
                       and carry on, which is what stops a function that is
                       mostly arithmetic with one host call at the end from
                       falling back to the interpreter entirely.

                       Only the shape where the result is dropped is accepted.
                       Keeping a result would mean holding a JSValue the
                       generated code cannot do arithmetic on, and asking for a
                       number later would deopt - re-running the frame, and with
                       it the call. A DOM mutation must not happen twice, so a
                       result we cannot use is a result we refuse to have; the
                       drop that follows in the bytecode confirms it is dead. */
                    int tc = cur[var_count + func_slot];
                    int nxt = pos + sz;
                    int ret_slot;

                    if (whale_dbg_env("WHALE_JIT_DUMP"))
                        fprintf(stderr, "[call] pos=%d argc=%d tc=%d slot=%d callslots=%d\n",
                                pos, argc, tc, WHALE_IS_SLOT(tc), WHALE_CALL_SLOTS);
                    if (!WHALE_IS_SLOT(tc) && tc != WHALE_T_SELF)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    if (argc > WHALE_CALL_SLOTS)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    /* Either the result is dead - the bytecode drops it right
                       after - or it is parked in a slot as an opaque value. A
                       result that is neither is refused: needing a number from
                       it later would deopt, and re-running this frame would run
                       the call a second time. */
                    if (nxt < len && (int)pc[nxt] == OP_drop) {
                        ret_slot = -1;
                    } else {
                        if (whale_objs >= WHALE_CALL_BASE)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        ret_slot = whale_objs++;
                    }
                    /* The arguments were materialised above, before this branch. */
                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];

                        /* WHALE_IS_SLOT covers OBJ, ARR and VAL: all three name a
                           slot holding a JSValue, and the copy below decodes the
                           slot the same way for each. Listing only VAL and OBJ is
                           what refused `f(arr)` once a parameter that is iterated
                           was correctly classified as a packed array. */
                        if (!whale_type_is_num(tk) && !WHALE_IS_SLOT(tk)) {
                            if (whale_dbg_env("WHALE_JIT_DUMP"))
                                fprintf(stderr, "[call] arg k=%d tk=%d rejected\n", k, tk);
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        }
                    }
                    fm = fold_mark();
                    for (k = 0; k < argc; k++) {
                        int tk = cur[var_count + sp - argc + k];

                        wk(JS_WK_IF); wt('('); wt('!');
                        if (whale_type_is_num(tk)) {
                            if (tk == WHALE_T_BOOL) {
                                wt_id("JS_WhaleObjSlotBool"); wt('('); wt_id("ctx"); wt(',');
                                wt_int(WHALE_CALL_BASE + k); wt(','); wt('('); wk(JS_WK_INT); wt(')');
                                wt('('); fold_inline(sp - argc + k); wt(')'); wt(')');
                            } else {
                                wt_id("JS_WhaleObjSlotNum"); wt('('); wt_id("ctx"); wt(',');
                                wt_int(WHALE_CALL_BASE + k); wt(',');
                                fold_inline(sp - argc + k); wt(')');
                            }
                        } else {
                            wt_id("JS_WhaleObjSlotCopy"); wt('('); wt_id("ctx"); wt(',');
                            wt_int(WHALE_IS_VAL(tk) ? WHALE_VAL_SLOT(tk) : WHALE_OBJ_SLOT(tk)); wt(',');
                            wt_int(WHALE_CALL_BASE + k); wt(')');
                        }
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    }
                    wk(JS_WK_IF); wt('('); wt('!');
                    if (tc == WHALE_T_SELF) {
                        /* WHALE_T_SELF is not a slot, so there is no JSValue to look up
                           in the frame; the helper takes the function from the frame
                           itself. */
                        wt_id("JS_WhaleCallSelfValue"); wt('('); wt_id("ctx"); wt(',');
                    } else {
                        wt_id("JS_WhaleCallValue"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_IS_VAL(tc) ? WHALE_VAL_SLOT(tc) : WHALE_OBJ_SLOT(tc)); wt(',');
                    }
                    wt_int(argc); wt(','); wt_int(WHALE_CALL_BASE); wt(',');
                    wt_int(ret_slot); wt(')'); wt(')');
                    /* The call threw. Route it to the local handler when one is
                       open - otherwise the exception would leave the function and
                       the try's own `return` would be reached as if the call had
                       succeeded (measured: `try { f(); return 0; } catch (e) {...}`
                       returned 0 with f throwing). With no handler open the old
                       deopt=2 path is right: the exception is pending and the
                       frame must not run again. */
                    wt('{');
                    whale_emit_pending_exception(handler);
                    wt('}');
                    fold_commit(fm);
                    cur[var_count + func_slot] = (ret_slot < 0)
                        ? (uint8_t)WHALE_T_UNKNOWN : WHALE_VAL_T(ret_slot);
                    sp = func_slot + 1;
                    break;
                }
                for (k = 0; k < argc; k++) {
                    if (!whale_type_is_num(cur[var_count + sp - argc + k]))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                }
                fm = fold_mark();
                wt('{'); wk(JS_WK_DOUBLE); wt_id("_an"); wt('['); wt_int(argc > 0 ? argc : 1); wt(']'); wt(';'); wk(JS_WK_DOUBLE); wt_id("_r"); wt('='); wt_int(0); wt(';'); wk(JS_WK_INT); wt_id("_dd"); wt('='); wt_int(0); wt(';');
                for (k = 0; k < argc; k++) {
                    wt_id("_an"); wt('['); wt_int(k); wt(']'); wt('='); fold_inline(sp - argc + k); wt(';');
                }
                wt_id("_r"); wt('='); wt_core_call("ctx", "args", "_an", "_dd", "_cref", "var_refs", (1u << 3) | (1u << 4)); wt(';');
                wk(JS_WK_IF); wt('('); wt_id("_dd"); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                {
                    /* `_r` is a local of THIS block, so it cannot be named by a
                       later use: two call sites would both say `_r` and the
                       second would clobber the first (`_r + _r`). The copy into
                       the value pool is what gives each call site its own name. */
                    int nm = whale_vserial++;   /* fresh name, never reused */
                    wt_arr("v", nm); wt('='); wt_id("_r"); wt(';'); wt('}');
                    fold_commit(fm);
                    whale_vname[func_slot] = nm;
                    whale_vmat[func_slot] = 1;
                    whale_vexpr[func_slot].inv = 0;
                }
                cur[var_count + func_slot] = WHALE_T_NUM;
                sp = func_slot + 1;
                /* A tail call has no `return` after it in the bytecode: the
                   interpreter drops the frame on the call itself. So the arm
                   has to emit the return, using the value the call produced.
                   Only the numeric shape is handled here - a parked (object)
                   result needs the ret_obj channel and the mixed-return
                   bookkeeping, and falling back to the step path for those
                   costs one function, not correctness. */
                if (is_tail) {
                    if (!whale_type_is_num(cur[var_count + func_slot]))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    if (whale_ret_obj || ret_is_bool != -1)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fm = fold_mark();
                    whale_comma_close();
                    wk(JS_WK_RETURN);
                    if (whale_vmat[func_slot])
                        wt_arr("v", whale_vname[func_slot]);
                    else
                        fold_inline(func_slot);
                    wt(';');
                    fold_commit(fm);
                    unreachable = 1;
                    sp = func_slot;
                }
            }
            break;

        case OP_add: case OP_sub: case OP_mul: case OP_div:
        case OP_lt: case OP_lte: case OP_gt: case OP_gte:
        case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
            {
                int is_cmp = 0;
                int opid = whale_binop_op(op, &is_cmp);

                ta = cur[var_count + sp - 2];
                tb = cur[var_count + sp - 1];
                if (opid < 0)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (!whale_type_is_num(ta) || !whale_type_is_num(tb)) {
                    /* One operand is opaque - a string, a null, a value from a call.
                       That used to abandon the whole function; the engine can do the
                       operation properly, so hand it over and carry on. This is what
                       lets a vnode record, whose key is a string, stay compiled.

                       `"c" + (i % 3)` gets the cached form first: it is one
                       engine call per iteration otherwise, and a render loop
                       does it on every node. */
                    {
                        int _okv = 0;

                        /* `"c" + (i % 3)`: the left side is a literal atom this
                           compilation pushed. Each push_atom_value takes a fresh
                           object slot, so the slot number identifies the atom -
                           no bytecode position matching needed. */
                        if (op == OP_add && WHALE_IS_VAL(ta) && whale_last_atom >= 0 &&
                            WHALE_VAL_SLOT(ta) == whale_last_atom_slot)
                            WHALE_EMIT_CONCAT_ATOM_INT(whale_last_atom, tb, sp - 2,
                                                       sp - 1, _okv);
                        /* A comparison on a parked operand: the answer is a
                           boolean, so it needs no result slot - one scratch slot
                           for the side that is still a double, and the value
                           comes back as 0/1. This is the opcode shape that
                           accounted for 426 refusals in the Vite census, all of
                           them `value === something` in a capacity probe, and
                           the three slots JS_WhaleBinopVal wants were exactly
                           what those functions had run out of. */
                        /* The guard has to count the slots this arm will
                           actually take: one per operand that is not already
                           parked. Asking for one while taking two handed out
                           slot 15, and WHALE_VAL_T(15) truncates to the bare
                           type byte (15 | 16<<4 = 271 -> 15) - a parked value
                           with slot -1, which is a wrong answer, not a
                           refusal. */
                        if (!_okv && is_cmp && (WHALE_IS_VAL(ta) || WHALE_IS_VAL(tb)) &&
                            (WHALE_IS_VAL(ta) || whale_type_is_num(ta)) &&
                            (WHALE_IS_VAL(tb) || whale_type_is_num(tb)) &&
                            whale_objs + (WHALE_IS_VAL(ta) ? 0 : 1) +
                            (WHALE_IS_VAL(tb) ? 0 : 1) <= WHALE_CALL_BASE) {
                            int _sa = WHALE_IS_VAL(ta) ? WHALE_VAL_SLOT(ta) : whale_objs++;
                            int _sb = WHALE_IS_VAL(tb) ? WHALE_VAL_SLOT(tb) : whale_objs++;
                            int _nm = whale_vserial++;
                            int _fm = fold_mark();

                            if (!WHALE_IS_VAL(ta)) {
                                WHALE_BOX_OPERAND(_sa, ta, sp - 2); wt(';');
                            }
                            if (!WHALE_IS_VAL(tb)) {
                                WHALE_BOX_OPERAND(_sb, tb, sp - 1); wt(';');
                            }
                            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCmpValNum");
                            wt('('); wt_id("ctx"); wt(','); wt_int(op); wt(',');
                            wt_int(_sa); wt(','); wt_int(_sb); wt(',');
                            wt('&'); wt_arr("v", _nm); wt(')'); wt(')');
                            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                            wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                            fold_commit(_fm);
                            whale_vname[sp - 2] = _nm;
                            whale_vmat[sp - 2] = 1;
                            whale_vexpr[sp - 2].inv = 0;
                            cur[var_count + sp - 2] = WHALE_T_BOOL;
                            _okv = 1;
                        }
                        if (!_okv)
                            WHALE_EMIT_BINOP_VAL(op, ta, tb, sp - 2, sp - 1, _okv);
                        if (!_okv)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    }
                    sp--;
                    break;
                }
                if (is_cmp) {
                    int btgt = 0, bis_true = 0, bisz = 0;

                    /* Compare-into-branch: `cmp; if_false/if_true` comes out as
                       one `if (!(a<b)) goto` instead of a boolean temporary
                       plus a test against zero. The temporary costs a statement
                       (spilled by TinyCC at every statement boundary) on every
                       iteration; the fused form costs the comparison alone.
                       `!(...)` rather than a flipped operator: for NaN the two
                       differ (`!(NaN<1)` is true, `NaN>=1` is false), and the
                       unfused form computes the former. Deferred locals are
                       flushed first - the branch leaves this position, and a
                       pending counter update would otherwise never be stored
                       (the loop would not terminate).
                       State machine mirrors the unfused two steps exactly (a
                       BOOL slot is recorded and then consumed, two pops): only
                       the emitted shape differs, so jump-target merges and
                       block-boundary materialisation see what they always saw.
                       That mirroring is load-bearing - skipping the fold_set
                       left stale slot types behind and broke objshape's
                       escaped phase with an empty `v[] = ()` store. */
                    if (whale_next_is_branch(pc, len, pos, sz, &btgt, &bis_true, &bisz) &&
                        whale_fuse_span_clear(targets, pos + sz, pos + sz + bisz)) {
                        int fm, cf;
                        int inva, invb;

                        local_flush_all(var_count);
                        /* An operand that is already a local's value must read
                           the *local*. `set_loc` leaves the value on the stack
                           and records it as the local's pending expression, so
                           the slot's tokens and `L<idx>` are the same value -
                           but inlining the tokens recomputes the statement.
                           minmax emitted `L4 = (i*3 + j*7 - 11);` and then
                           `if ((i*3 + j*7 - 11) < L0)`: the same arithmetic
                           twice, 16M times. This has to run BEFORE
                           fold_materialize_live, or that turns the slot into a
                           `_wsv[]` temporary and the copy is back.

                           `whale_slot_local` is only a *hint* that some earlier
                           set_loc left this slot and that local equal; the local
                           may have been written again since. The token range is
                           what proves it: it was recorded by that same set_loc,
                           and if the slot still carries that very range, the
                           slot and the local are still the same value. */
                        {
                            int kk;

                            for (kk = sp - 2; kk <= sp - 1; kk++) {
                                int ml = -1;

                                if (kk >= 0 && kk < WHALE_STACK_SLOTS &&
                                    whale_slot_local[kk] >= 0 &&
                                    whale_slot_local_off[kk] == whale_vexpr[kk].off &&
                                    whale_slot_local_len[kk] == whale_vexpr[kk].len)
                                    ml = whale_slot_local[kk];
                                if (ml < 0)
                                    ml = whale_range_local(whale_vexpr[kk].off,
                                                           whale_vexpr[kk].len);
                                if (ml >= 0 && ml < var_count) {
                                    /* Replace the operand's pending range with
                                       just the local's name. `wt_vname` takes a
                                       *name number*, not a local index, so the
                                       name has to be emitted as a token and
                                       recorded as the slot's range. */
                                    int nm = fold_mark();

                                    wt_slot("L", ml);
                                    fold_set_nocap(kk, nm, 0);
                                }
                            }
                        }
                        /* the two operands are consumed by the fused compare;
                           anything below them crosses the branch, so it needs the
                           canonical slot name (see fold_materialize_live) */
                        fold_materialize_live(sp - 2, cur, var_count);
                        inva = whale_vexpr[sp - 2].inv;
                        invb = whale_vexpr[sp - 1].inv;
                        fm = fold_mark();
                        wt('('); fold_inline(sp - 2); wt_op(opid); fold_inline(sp - 1); wt(')');
                        /* The comparison must NOT be spilled. fold_set()
                           materialises a range longer than whale_expr_max, and
                           that defeats the whole point here: the fused form
                           exists to keep the comparison inside the `if`. minmax's
                           `v < lo` is 25 tokens against a 24 ceiling, so it was
                           written to `_wsv[0]` and re-tested - two extra memory
                           ops per trip. Record the range without the ceiling
                           check; the commit below is what emits it. */
                        fold_set_nocap(sp - 2, fm, inva && invb);
                        cur[var_count + sp - 2] = WHALE_T_BOOL;
                        sp--;
                        cf = fold_mark();
                        wk(JS_WK_IF); wt('(');
                        if (!bis_true)
                            wt('!');
                        wt('('); fold_inline(sp - 1); wt(')');
                        wt(')'); wk(JS_WK_GOTO); wt_slot("L", btgt); wt(';');
                        fold_commit(cf);
                        sp--;
                        if ((btgt >= 0) && (btgt <= len) && (!seen[btgt])) {
                            cur[state_len - 1] = (whale_ty_t)sp;
                            seen[btgt] = 1;
                            memcpy(snap + (size_t)btgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                        }
                        pos += sz + bisz;
                        continue;
                    }
                    {
                        int fm = fold_mark();
                        int inva, invb;

                        inva = whale_vexpr[sp - 2].inv;
                        invb = whale_vexpr[sp - 1].inv;
                        wt('('); fold_inline(sp - 2); wt_op(opid); fold_inline(sp - 1); wt(')'); wt('?'); wt_int(1); wt(':'); wt_int(0);
                        fold_set(sp - 2, fm, inva && invb);
                        cur[var_count + sp - 2] = WHALE_T_BOOL;
                    }
                } else {
                    int fm;
                    int inva, invb;
                    double lv;
                    int keep = -1;   /* 0 = result is the left operand, 1 = right */

                    inva = whale_vexpr[sp - 2].inv;
                    invb = whale_vexpr[sp - 1].inv;
                    /* Algebraic identities that remove the operation entirely.
                       These belong here, not only in the load/load/binop
                       peephole above: that one needs both operands to be
                       *loads*, so it misses `s = s / 1.0` as soon as `s` holds
                       a deferred expression from an earlier store - which is
                       exactly the shape ident.js is made of, and the reason
                       those identities survived into the generated C.

                       Deliberately NOT here: `x + 0.0` (-0 + 0 is +0) and
                       `x * 0` (NaN * 0 is NaN). `x - 0.0` IS an identity
                       (-0 - 0 == -0), but only for +0: `x - (-0.0)` turns -0
                       into +0, so the sign is checked. */
                    if (opid == JS_OP_MUL) {
                        if (whale_lit_val(sp - 1, &lv) && lv == 1.0)
                            keep = 0;
                        else if (whale_lit_val(sp - 2, &lv) && lv == 1.0)
                            keep = 1;
                    } else if (opid == JS_OP_DIV) {
                        if (whale_lit_val(sp - 1, &lv) && lv == 1.0)
                            keep = 0;
                    } else if (opid == JS_OP_SUB) {
                        if (whale_lit_val(sp - 1, &lv) && whale_lit_is_pos_zero(lv))
                            keep = 0;
                    }
                    if (keep >= 0) {
                        int src = keep == 0 ? sp - 2 : sp - 1;

                        fm = fold_mark();
                        fold_inline(src);
                        fold_set(sp - 2, fm, keep == 0 ? inva : invb);
                        cur[var_count + sp - 2] =
                            (whale_ty_t)(keep == 0 ? ta : tb);
                        sp--;
                        break;
                    }
                    fm = fold_mark();
                    fold_inline(sp - 2); wt_op(opid); fold_inline(sp - 1);
                    fold_set(sp - 2, fm, inva && invb);
                    cur[var_count + sp - 2] = WHALE_T_NUM;
                }
                sp--;
            }
            break;
        case OP_mod:
            ta = cur[var_count + sp - 2];
            tb = cur[var_count + sp - 1];
            if (!whale_type_is_num(ta) || !whale_type_is_num(tb))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            {
                int fm;
                int pow2 = 0;

                /* A divisor that is a compile-time power of two lets the whole
                   modulo become a mask. The value is readable the same way
                   fold_toint32 reads an iconst: a single-token expression that is
                   not a named variable is a literal, and its value sits in gw_num.
                   This is the shape `(a + i * 3) % 65536` has. */
                if (tb == WHALE_T_ICONST && !whale_vmat[sp - 1] &&
                    whale_vexpr[sp - 1].len == 1) {
                    double bv = gw_num[whale_vexpr[sp - 1].off];

                    if (bv > 0 && bv <= 2147483648.0 && bv == (double)(long long)bv &&
                        (((long long)bv & ((long long)bv - 1)) == 0))
                        pow2 = (int)bv;
                }

                /* Both sides already int32 with a nonzero constant divisor: a
                   bare C remainder is the whole operation. C's % takes the
                   dividend's sign exactly like JS, both sides are in int range
                   so there is no UB (INT_MIN % -1 needs a -1 divisor, and only
                   positive constants qualify), and the fmod fallback is dead -
                   so unlike fold_mod this emits no guard at all. This is the
                   shape `v % 7` has when v is a bitwise result. */
                if (pow2 == 0 &&
                    (ta == WHALE_T_I32 || ta == WHALE_T_ICONST ||
                     ta == WHALE_T_IBIT) &&
                    tb == WHALE_T_ICONST && !whale_vmat[sp - 1] &&
                    whale_vexpr[sp - 1].len == 1) {
                    double bv = gw_num[whale_vexpr[sp - 1].off];

                    if (bv > 0 && bv <= 2147483647.0 && bv == (double)(int)bv) {
                        int fm = fold_mark();
                        int inva = whale_vexpr[sp - 2].inv;

                        wt('('); wk(JS_WK_DOUBLE); wt(')');
                        wt('('); wt('('); wk(JS_WK_INT); wt(')');
                        if (ta == WHALE_T_ICONST && !whale_vmat[sp - 2] &&
                            whale_vexpr[sp - 2].len == 1)
                            wt_int((int)gw_num[whale_vexpr[sp - 2].off]);
                        else {
                            wt('('); fold_inline(sp - 2); wt(')');
                        }
                        wt('%'); wt_int((int)bv); wt(')');
                        fold_set(sp - 2, fm, inva);
                        cur[var_count + sp - 2] = WHALE_T_I32;
                        sp--;
                        break;
                    }
                }

                /* The form fold_mod emits mentions each operand up to four times
                   (two range tests, the fast path, the fmod fallback), so a long
                   pending expression gets a name first: inlining it into all
                   those copies copies it, copies of copies included. One `%` in
                   a loop generated kilobytes of C that way. A short operand (a
                   variable or a few tokens) inlines directly - naming it first
                   only adds a pure-copy statement (`v[n] = (L1)`) per % per
                   iteration. This has to happen before fold_mark():
                   materialising appends statements, and anything inside the
                   marked range would be treated as part of the expression. */
                if (!whale_vmat[sp - 2] && whale_vexpr[sp - 2].len > 8)
                    fold_materialize(sp - 2);
                if (!whale_vmat[sp - 1] && whale_vexpr[sp - 1].len > 8)
                    fold_materialize(sp - 1);
                /* TinyCC 0.9.27 miscompiles a two-argument float call when the
                   first argument is a compound expression: while evaluating the
                   second one it uses the register holding the first as scratch,
                   so both arrive holding the second's value. `(i*1.5) % 3` came
                   out as `fmod(3,3)` = 0. temp/argshape.c pins it down: fmod(a, 3)
                   with `a` a local is right, fmod(i*1.5, 3) is not, and the
                   single-argument case is unaffected. Only the dividend needs a
                   name - the divisor here is a constant - and only when it is
                   compound: materialising a single token would just add a store
                   and a load per iteration. */
                if (!whale_vmat[sp - 2] && whale_vexpr[sp - 2].len > 1)
                    fold_materialize(sp - 2);
                fm = fold_mark();
                {
                    int inva = whale_vexpr[sp - 2].inv;
                    int invb = whale_vexpr[sp - 1].inv;

                    if (pow2 > 0) {
                    /* `% 2^k` is `& (2^k - 1)`, and idiv is the slowest integer
                       instruction there is - about 26 cycles against 1. The
                       reduction only holds for a non-negative dividend: JS's %
                       takes the sign of the dividend (-1 % 4 is -1) while the mask
                       does not (-1 & 3 is 3), and -0 stays -0 rather than 0. So
                       test `> 0` and leave fmod on the cold branch, exactly the
                       guard fold_mod already uses.
                       Measured before this: (a + i*3) % 65536 ran 113ms against
                       node's 11ms. V8 reaches 11ms by doing precisely this, so the
                       idiv was the whole gap - there was no boxing left to remove.
                       Plain C shows the same thing: guarded idiv 1776ms, bare idiv
                       1781ms, fmod 3028ms per 2e8 operations. The guard is free. */
                    wt('('); fold_inline(sp - 2); wt_op(JS_OP_GT); wt_int(0); wt(')');
                    /* The mask only equals `%` when the dividend is an integer:
                       1.5 % 2 is 1.5, but (int)1.5 & 1 is 1. The range test
                       alone accepted every positive double, so `(i*1.5) % 2`
                       summed 10000 where JS says 15000. Same integrality test
                       the fold_mod guard uses. */
                    wt_op(JS_OP_AND); wt('('); fold_inline(sp - 2); wt_op(JS_OP_LE);
                    wt_num(2147483647.0); wt(')');
                    wt_op(JS_OP_AND); wt('('); fold_inline(sp - 2); wt_op(JS_OP_EQ);
                    wt('('); wk(JS_WK_INT); wt(')'); fold_inline(sp - 2); wt(')');
                    wt('?'); wt('('); wk(JS_WK_DOUBLE); wt(')');
                    wt('('); wt('('); wk(JS_WK_INT); wt(')'); fold_inline(sp - 2);
                    wt('&'); wt_int(pow2 - 1); wt(')');
                    wt(':'); wt_id("fmod"); wt('('); fold_inline(sp - 2);
                    wt(','); wt_int(pow2); wt(')');
                    } else {
                        fold_mod(sp - 2, sp - 1);
                    }
                    fold_set(sp - 2, fm, inva && invb);
                }
            }
            cur[var_count + sp - 2] = WHALE_T_NUM;
            sp--;
            break;
        /* Bitwise operators are defined on int32, so both operands go through
           ToInt32 and the result comes back into the double domain. The shift
           counts are taken mod 32, as JS specifies (a plain C shift by >= 32
           is undefined). */
        case OP_and: case OP_or: case OP_xor:
            ta = cur[var_count + sp - 2];
            tb = cur[var_count + sp - 1];
            if (!whale_type_is_num(ta) || !whale_type_is_num(tb)) {
                /* One side is opaque - `(s + f(i)) & 0xffff` where `s + f(i)`
                   came back from JS_WhaleBinopVal as a parked JSValue. The
                   engine owns the int32 coercion (`ToInt32` on a string is not
                   a C cast), so hand it the one operation.

                   The answer comes back as a double, not as a parked value:
                   `& | ^` is int32 by definition, so the result is a number
                   whatever the operands were. Returning a slot instead would
                   make the loop-carried local a VAL, and the back edge then
                   conflicts with the entry edge's NUM - which refused the
                   whole function (`run` in call_chain: `s = (s + c(i)) & 0xffff`).

                   A boolean is not opaque to JS and must not take this route:
                   the generator's 0/1 is exactly what a bitwise op wants.
                   Numbers on both sides keep the direct C emission below. */
                int _okb = 0;

                if ((WHALE_IS_VAL(ta) || WHALE_IS_VAL(tb)) &&
                    (WHALE_IS_VAL(ta) || whale_type_is_num(ta)) &&
                    (WHALE_IS_VAL(tb) || whale_type_is_num(tb)) &&
                    whale_objs + (WHALE_IS_VAL(ta) ? 0 : 1) +
                    (WHALE_IS_VAL(tb) ? 0 : 1) <= WHALE_CALL_BASE) {
                    int _sa = WHALE_IS_VAL(ta) ? WHALE_VAL_SLOT(ta) : whale_objs++;
                    int _sb = WHALE_IS_VAL(tb) ? WHALE_VAL_SLOT(tb) : whale_objs++;
                    int _nm = whale_vserial++;
                    int _fm = fold_mark();

                    if (!WHALE_IS_VAL(ta)) {
                        WHALE_BOX_OPERAND(_sa, ta, sp - 2); wt(';');
                    }
                    if (!WHALE_IS_VAL(tb)) {
                        WHALE_BOX_OPERAND(_sb, tb, sp - 1); wt(';');
                    }
                    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleBitopVal");
                    wt('('); wt_id("ctx"); wt(','); wt_int(op); wt(',');
                    wt_int(_sa); wt(','); wt_int(_sb); wt(',');
                    wt('&'); wt_arr("v", _nm); wt(')'); wt(')');
                    wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(_fm);
                    whale_vname[sp - 2] = _nm;
                    whale_vmat[sp - 2] = 1;
                    whale_vexpr[sp - 2].inv = 0;
                    cur[var_count + sp - 2] = WHALE_T_NUM;
                    _okb = 1;
                }
                if (!_okb)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                sp--;
                break;
            }
            /* Bare-int production: when both operands are int-clean the C
               operands are already ints (fold_toint32 of I32/ICONST is a cast,
               of IBIT nothing at all), so the `(double)` wrapper is pure
               noise - skip it and mark the result IBIT. A NUM operand keeps
               the old wrapped form (I32): its `(long long)` truncation is
               semantically load-bearing. */
            if (whale_type_is_intclean(ta) && whale_type_is_intclean(tb)) {
                int fm = fold_mark();
                int inva = whale_vexpr[sp - 2].inv;
                int invb = whale_vexpr[sp - 1].inv;

                wt('(');
                fold_toint32(sp - 2, cur[var_count + sp - 2]);
                wt(op == OP_and ? '&' : op == OP_or ? '|' : '^');
                fold_toint32(sp - 1, cur[var_count + sp - 1]);
                wt(')');
                fold_set(sp - 2, fm, inva && invb);
                cur[var_count + sp - 2] = WHALE_T_IBIT;
                sp--;
                break;
            }
            {
                int fm = fold_mark();
                int inva = whale_vexpr[sp - 2].inv;
                int invb = whale_vexpr[sp - 1].inv;

                wt('('); wk(JS_WK_DOUBLE); wt(')'); wt('(');
                fold_toint32(sp - 2, cur[var_count + sp - 2]);
                wt(op == OP_and ? '&' : op == OP_or ? '|' : '^');
                fold_toint32(sp - 1, cur[var_count + sp - 1]);
                wt(')');
                fold_set(sp - 2, fm, inva && invb);
            }
            cur[var_count + sp - 2] = WHALE_T_I32;   /* & | ^ are int32 by definition */
            sp--;
            break;
        case OP_shl: case OP_shr: case OP_sar:
            ta = cur[var_count + sp - 2];
            tb = cur[var_count + sp - 1];
            if (!whale_type_is_num(ta) || !whale_type_is_num(tb))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            /* Bare-int production for `<<`/`>>` (never `>>>`: unsigned, may
               exceed int32). Same deal as `& | ^` above. */
            if (op != OP_shr && whale_type_is_intclean(ta) &&
                whale_type_is_intclean(tb)) {
                int fm = fold_mark();
                int inva = whale_vexpr[sp - 2].inv;
                int invb = whale_vexpr[sp - 1].inv;

                wt('(');
                fold_toint32(sp - 2, cur[var_count + sp - 2]);
                wt_op(op == OP_shl ? JS_OP_SHL : JS_OP_SAR);
                wt('('); fold_toint32(sp - 1, cur[var_count + sp - 1]); wt('&'); wt_int(31); wt(')');
                wt(')');
                fold_set(sp - 2, fm, inva && invb);
                cur[var_count + sp - 2] = WHALE_T_IBIT;
                sp--;
                break;
            }
            {
                int fm = fold_mark();
                int inva = whale_vexpr[sp - 2].inv;
                int invb = whale_vexpr[sp - 1].inv;

                /* `(double)(<shift>)`, with the shift INSIDE the cast.

                   This used to open `(double)(` and, for `>>>`, close it
                   immediately with `unsigned int)` before the shift, giving
                   `(double)(unsigned int) <operand> >> n`. C parses that as
                   `(double)(unsigned int)` applied to a full cast-expression,
                   so the shift lands between a double and an int and the unit
                   does not compile at all: `invalid operands to binary >>`.
                   The generator then reported `invalid operands for binary
                   operation` and the function fell back to the interpreter.

                   Wrapping the whole shift in the cast is also what the
                   operator means: `>>>` is a uint32 shift whose result is a
                   Number, so the (double) has to be outside and the
                   (unsigned int) inside. */
                /* `>>>` is ToUint32(a) >> (b & 31), so the unsigned cast has
                   to wrap the OPERAND, not the shift.

                   It used to close after the whole shift -
                   `(unsigned int)(a >> n)` - which arithmetic-shifts first and
                   only then reinterprets the sign. For a = -1 that is
                   (unsigned)-1 = 4294967295 instead of the correct
                   1073741823, and the error is invisible whenever the
                   interpreter ran the same expression instead (the probe
                   reported the right hash with WHALE_JIT_HOT set and the
                   wrong one without). */
                wt('('); wk(JS_WK_DOUBLE); wt(')'); wt('(');
                if (op == OP_shr) { wt('('); wk(JS_WK_UNSIGNED); wk(JS_WK_INT); wt(')'); wt('('); }
                fold_toint32(sp - 2, cur[var_count + sp - 2]);
                if (op == OP_shr)
                    wt(')');
                /* one token, not two '<' - there is no lexer to join them */
                wt_op(op == OP_shl ? JS_OP_SHL : JS_OP_SAR);
                wt('('); fold_toint32(sp - 1, cur[var_count + sp - 1]); wt('&'); wt_int(31); wt(')');
                wt(')');
                fold_set(sp - 2, fm, inva && invb);
            }
            /* >>> is unsigned, so its result can exceed int32; << and >> cannot */
            cur[var_count + sp - 2] = (op == OP_shr) ? WHALE_T_NUM : WHALE_T_I32;
            sp--;
            break;
        case OP_neg:
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            {
                int fm = fold_mark();
                int inv = whale_vexpr[sp - 1].inv;

                /* In C, -(0) is an integer zero and -INT_MIN overflows.
                   JS negation always takes a floating-point operand. */
                wt('-'); wt('('); wk(JS_WK_DOUBLE); wt(')');
                fold_inline(sp - 1);
                fold_set(sp - 1, fm, inv);
            }
            cur[var_count + sp - 1] = WHALE_T_NUM;
            break;
        case OP_plus:
            /* +x on a number is the identity */
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            cur[var_count + sp - 1] = WHALE_T_NUM;
            break;
        /* QuickJS has two different operators here: `lnot` is the logical
           `!x`, while `not` is the bitwise `~x`. Treating `not` as `!x` made
           every `~x` in a JIT'd function return 0 or 1. */
        case OP_lnot:
            {
                int topt = cur[var_count + sp - 1];
                int fm, inv;

                /* A parked operand: the result of a call, a field read as a
                   value, a string. `!shallowEq(a, b)` is exactly that shape, and
                   refusing it took the whole function down. JS_ToBool is the
                   engine's own answer, and the only non-boolean reply is -1,
                   which is its bad-slot answer - treated as an engine failure,
                   as the branch arm does. */
                if (!whale_type_is_num(topt)) {
                    int nm, bfm, cslot;

                    if (!WHALE_IS_SLOT(topt))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    cslot = WHALE_SLOT(topt);
                    nm = whale_vserial++;
                    bfm = fold_mark();
                    wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
                    wt_id("JS_WhaleObjToBool"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(cslot); wt(')'); wt(';');
                    wk(JS_WK_IF); wt('('); wt_arr("v", nm); wt_op(JS_OP_LT); wt_int(0);
                    wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                    fold_commit(bfm);
                    whale_vname[sp - 1] = nm;
                    whale_vmat[sp - 1] = 1;
                    whale_vexpr[sp - 1].inv = 0;
                    topt = WHALE_T_I32;
                }
                fm = fold_mark();
                inv = whale_vexpr[sp - 1].inv;
                /* No branch fusion for `!x`: the int32 single-comparison form
                   already removed the NaN arm at the lnot itself, so a fused
                   branch would emit exactly what the unfused path does. */
                /* !x is true for 0 and for NaN. An int32 is never NaN, so a
                   known-int32 operand folds to a single comparison (and stops
                   tripling the operand's tokens - the untyped form names it
                   three times). IBIT rides along: a bare int is never NaN. */
                if (topt == WHALE_T_I32 || topt == WHALE_T_ICONST ||
                    topt == WHALE_T_IBIT) {
                    wt('('); fold_inline(sp - 1); wt_op(JS_OP_EQ); wt_int(0); wt(')');
                    wt('?'); wt_int(1); wt(':'); wt_int(0);
                } else {
                    wt('('); wt('('); fold_inline(sp - 1); wt_op(JS_OP_NE); fold_inline(sp - 1); wt(')');
                    wt_op(JS_OP_OR); wt('('); fold_inline(sp - 1); wt_op(JS_OP_EQ); wt_int(0); wt(')'); wt(')');
                    wt('?'); wt_int(1); wt(':'); wt_int(0);
                }
                fold_set(sp - 1, fm, inv);
                cur[var_count + sp - 1] = WHALE_T_BOOL;
            }
            break;
        case OP_not:
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            /* Bare-int `~x` when the operand is int-clean (IBIT needs no
               conversion at all). Otherwise the wrapped form as before. */
            if (whale_type_is_intclean(cur[var_count + sp - 1])) {
                int fmn = fold_mark();
                int invn = whale_vexpr[sp - 1].inv;

                wt('~'); fold_toint32(sp - 1, cur[var_count + sp - 1]);
                fold_set(sp - 1, fmn, invn);
                cur[var_count + sp - 1] = WHALE_T_IBIT;
                break;
            }
            {
                int fm = fold_mark();
                int inv = whale_vexpr[sp - 1].inv;

                wt('('); wk(JS_WK_DOUBLE); wt(')'); wt('~'); fold_toint32(sp - 1, cur[var_count + sp - 1]);
                fold_set(sp - 1, fm, inv);
            }
            cur[var_count + sp - 1] = WHALE_T_I32;
            break;
        /* `x++` as an expression: the original value stays and the incremented
           one is pushed above it (n_pop 1, n_push 2). It appears where the
           parser could not fuse the increment into inc_loc: `let` counters in a
           `for` head are the common case, because the fused form is only
           recognised for a plain put_loc.

           The old value has to be readable afterwards - that is what `post`
           means - so it becomes a real variable first. Copying the source's
           fold state into the new slot and re-inlining it there (what OP_dup
           does, correctly, for a *pure* copy) is wrong here: the source's
           tokens are still in the sink, and re-emitting them puts a second
           copy in the output, which the next commit writes as a stray
           expression - and a `let` counter that never advances is an infinite
           loop, not a wrong number. */
        case OP_post_inc: case OP_post_dec:
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            {
                int fm;

                fold_materialize(sp - 1);
                fm = fold_mark();
                fold_inline(sp - 1);
                wt(op == OP_post_inc ? '+' : '-'); wt_int(1);
                fold_set(sp, fm, 0);   /* reads a variable that changes: never invariant */
                cur[var_count + sp] = WHALE_T_NUM;
                sp++;
            }
            break;
        case OP_inc: case OP_dec:
            if (!whale_type_is_num(cur[var_count + sp - 1]))
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            {
                int fm = fold_mark();
                int inv = whale_vexpr[sp - 1].inv;

                fold_inline(sp - 1); wt(op == OP_inc ? '+' : '-'); wt_int(1);
                fold_set(sp - 1, fm, inv);
            }
            cur[var_count + sp - 1] = WHALE_T_NUM;
            break;
        case OP_inc_loc:
            {
                int idx = (int)pc[pos + 1];
                int fm, d;
                if (idx < 0 || idx >= var_count || !whale_type_is_num(cur[idx]))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                /* Int-region induction step: `I<g>++`, no conversion, no
                   deferred expression (the mirror is always a plain
                   variable). Type stays I32 - the value cannot leave int32:
                   the entry guard capped the trip count at 2^30. */
                if (whale_int_ok && idx >= 0 && idx < WHALE_JIT_MAX_SLOTS &&
                    whale_int_mirror[idx] && whale_int_in &&
                    idx == whale_int_g) {
                    /* `i++` is its own statement, so every store still pending
                       from the statement before it has to land first. Flushing
                       only i left `s += i * 2` deferred, and its commit then
                       came *after* the increment: the emitted loop ran
                       `i = i + 1; s = s + i * 2`, which accumulates the already
                       incremented counter and adds one term per trip. */
                    for (d = 0; d < var_count; d++)
                        local_materialize(d);
                    fm = fold_mark();
                    /* `I<g> = I<g> + 1`, not `I<g>++`: the token stream has
                       no `++` token (two separate `+` pushes parse as binary
                       plus then unary plus, i.e. `expected expression`), and
                       a new operator id is not worth it for one site. */
                    wt_slot("I", idx); wt('=');
                    wt_slot("I", idx); wt('+'); wt_int(1);
                    wt(';');
                    fold_commit(fm);
                    cur[idx] = WHALE_T_I32;
                    whale_lo_c[idx] = 0;
                    break;
                }
                /* `L++` folds like add_loc: the current value may still be a
                   pending expression, so it is written out first. The result
                   names the variable L<idx> - never invariant. */
                local_materialize(idx);
                fm = fold_mark();
                wt_slot("L", idx); wt('+'); wt_int(1);
                local_set(idx, fm, 0);
                cur[idx] = WHALE_T_NUM;
                whale_lo_c[idx] = 0;
            }
            break;
        case OP_drop:
            if (sp <= 0)
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            /* the value just disappears; its expression is never inlined and
               the slot is overwritten by the next push */
            {
                int dt = cur[var_count + sp - 1];

                /* An object a call result was parked in is dead once it is
                   dropped, and the slot can go back to the allocator. Without
                   this the object-slot counter only ever grew, and a script
                   whose whole body is `console.log(...)` four times - which is
                   every test script and the top-level <eval> of every perftest
                   case - ran out at WHALE_CALL_BASE (15) and was refused.

                   Only for a slot the drop actually kills: WHALE_IS_SLOT and
                   not also named by a local or another stack slot, so nothing
                   can read it afterwards. Reclaiming is a high-water reset, not
                   a free list: whale_objs can only go back to the highest slot
                   still live, which keeps the arithmetic trivially right. */
                if (WHALE_IS_SLOT(dt)) {
                    int sl = WHALE_SLOT(dt);
                    int k2, live = 0;

                    for (k2 = 0; k2 < sp - 1; k2++)
                        if (WHALE_IS_SLOT(cur[var_count + k2]) &&
                            WHALE_SLOT(cur[var_count + k2]) == sl)
                            { live = 1; break; }
                    for (k2 = 0; k2 < var_count && !live; k2++)
                        if (WHALE_IS_SLOT(cur[k2]) && WHALE_SLOT(cur[k2]) == sl)
                            live = 1;
                    if (!live && sl + 1 == whale_objs)
                        whale_objs = sl;
                }
            }
            sp--;
            break;
        case OP_dup:
            if (sp <= 0)
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            /* Both slots share the expression. It has no side effects, so
               inlining it twice is fine - but the *name* has to travel too.
               When the source is already materialised (vmat 1), the copy
               inherits that flag, so fold_materialize_live skips it and
               fold_inline emits whale_vname[copy] - which was never written
               and still holds whatever an earlier slot left there. Measured:
               `a.line < b.line || !(a.line > b.line) && a.column < b.column`
               compiled to a branch on `b.line` instead of on the `!` result,
               so the function answered true where it should answer false. */
            whale_vexpr[sp] = whale_vexpr[sp - 1];
            whale_vmat[sp] = whale_vmat[sp - 1];
            whale_vname[sp] = whale_vname[sp - 1];
            cur[var_count + sp] = cur[var_count + sp - 1];
            sp++;
            break;

        case OP_if_false8: case OP_if_true8: case OP_if_false: case OP_if_true:
            {
                int is8 = (op == OP_if_false8 || op == OP_if_true8);
                int is_true = (op == OP_if_true8 || op == OP_if_true);
                int tgt = is8 ? (pos + 1 + (int8_t)pc[pos + 1])
                              : (pos + 1 + (int32_t)whale_get_u32(pc + pos + 1));
                int fm;

                t = cur[var_count + sp - 1];
                /* A condition that is not a double: a boxed boolean from a
                   comparison of objects, a value from a call, a field read as a
                   value. `new Date(0); d.getTime() === 0 ? ...` is the shape -
                   strict_eq on two parked values produces a parked boolean, and
                   the branch then had no numeric operand and took the whole
                   function down. Ask the engine for the truthiness instead; the
                   result is a plain double, so everything downstream is
                   unchanged. */
                if (!whale_type_is_num(t)) {
                    if (!WHALE_IS_SLOT(t))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    {
                        int nm = whale_vserial++;
                        int bfm = fold_mark();

                        wk(JS_WK_IF); wt('('); wt('!'); wt('(');
                        wt_arr("v", nm); wt('='); wt('('); wk(JS_WK_DOUBLE); wt(')');
                        wt_id("JS_WhaleObjToBool"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_SLOT(t)); wt(')'); wt(')'); wt(')'); wt(';');
                        /* -1 is the helper's "bad slot" answer; treat it like an
                           engine failure and let the interpreter have the call. */
                        wk(JS_WK_IF); wt('('); wt_arr("v", nm); wt_op(JS_OP_LT); wt_int(0);
                        wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                        wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
                        fold_commit(bfm);
                        whale_vname[sp - 1] = nm;
                        whale_vmat[sp - 1] = 1;
                        whale_vexpr[sp - 1].inv = 0;
                        cur[var_count + sp - 1] = WHALE_T_NUM;
                    }
                    t = cur[var_count + sp - 1];
                }
                if (!whale_type_is_num(t))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                /* Everything below the condition stays live across the branch:
                   `a && b` (dup; if_false) and `c ? a+1 : b+2` (if_false; ...;
                   goto) both leave a value on the stack that the join reads.
                   A pending expression lives in the fold sink, and the branch's
                   own commit drains it - so it has to become a variable on this
                   edge. The join's materialisation runs only on the fall-through
                   edge, so this edge has to write the name the join will read -
                   the canonical slot variable, see fold_materialize_live. */
                fold_materialize_live(sp - 1, cur, var_count);
                /* Conditional ToPropertyKey on computed writes. A nullish
                   receiver skips the coercion until after the RHS. Keep the
                   key in a fresh slot on either edge, without overwriting
                   the original argument or re-running its coercion. */
                if (sp >= 3 && is_true && tgt == pos + sz + 3 && tgt < len &&
                    pc[pos + sz] == OP_swap && pc[pos + sz + 1] == OP_to_propkey &&
                    pc[pos + sz + 2] == OP_swap &&
                    whale_fuse_span_clear(targets, pos + sz, tgt) &&
                    WHALE_IS_SLOT(cur[var_count + sp - 3])) {
                    int key_sp = sp - 2;
                    int src = WHALE_SLOT(cur[var_count + sp - 3]);

                    fm = fold_mark();
                    wk(JS_WK_IF); wt('('); fold_inline(sp - 1); wt_op(JS_OP_EQ); wt_int(0);
                    wt(')'); wt('{');
                    fold_commit(fm);
                    if (!whale_step_emit(OP_to_propkey, pos + sz + 1, &key_sp,
                                         cur, var_count, stack_size, handler))
                        { whale_out_line = __LINE__; goto out; }
                    fm = fold_mark();
                    wt('}'); wk(JS_WK_ELSE); wt('{');
                    wt_id("JS_WhaleObjSlotCopy"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(src); wt(','); wt_int(WHALE_SLOT(cur[var_count + sp - 3]));
                    wt(')'); wt(';'); wt('}');
                    fold_commit(fm);
                    sp--;
                    sz += 3;
                    break;
                }
                whale_selfjump_before = *whale_out_len;
                fm = fold_mark();
                wk(JS_WK_IF); wt('('); fold_inline(sp - 1); wt_op(is_true ? JS_OP_NE : JS_OP_EQ); wt_int(0); wt(')'); wk(JS_WK_GOTO); wt_slot("L", tgt); wt(';');
                fold_commit(fm);
                whale_selfjump_tgt = tgt;
                whale_selfjump_after = *whale_out_len;
                whale_selfjump_buf = whale_out_len;
                sp--;
                /* the edge leaving this jump defines the target state */
                if ((tgt >= 0) && (tgt <= len) && (!seen[tgt])) {
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[tgt] = 1;
                    memcpy(snap + (size_t)tgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                }
                /* This edge is the only one that reaches a rotated loop body:
                   its snapshot exists now, so emit the body and come back here
                   afterwards (see the top of this loop). The fall-through of the
                   branch has to skip the body, so it jumps to a label the resume
                   position will define. */
                if (whale_rot_n > 0 && whale_rot_body[whale_rot_n - 1] == tgt &&
                    seen[tgt] && !whale_rot_inbody[whale_rot_n - 1]) {
                    int rfm, lvl = whale_rot_n - 1;

                    whale_rot_resume_pos[lvl] = pos + sz;
                    whale_rot_resume_sp[lvl] = sp;
                    whale_rot_resume_unreach[lvl] = unreachable;
                    whale_rot_resume_sj[lvl] = whale_selfjump_tgt;
                    memcpy(whale_rot_saved + (size_t)lvl * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                    whale_rot_inbody[lvl] = 1;
                    targets[whale_rot_resume_pos[lvl]] = 1;
                    whale_selfjump_tgt = -1;
                    whale_comma_close();
                    rfm = fold_mark();
                    wk(JS_WK_GOTO); wt_slot("L", whale_rot_resume_pos[lvl]); wt(';');
                    fold_commit(rfm);
                    unreachable = 0;
                    pos = tgt;
                    continue;
                }
            }
            break;
        case OP_goto8: case OP_goto: case OP_goto16:
            {
                int tgt = (op == OP_goto8) ? (pos + 1 + (int8_t)pc[pos + 1])
                        : (op == OP_goto16) ? (pos + 1 + (int16_t)whale_get_u16(pc + pos + 1))
                                           : (pos + 1 + (int32_t)whale_get_u32(pc + pos + 1));
                int fm;

                /* Same rule as the conditional: an unconditional jump also ends
                   the block, and the values it carries on the operand stack must
                   be variables before the edge. `c ? a + 1 : b + 2` stored into a
                   local is `... goto L; L2: <b>; L:` - the true arm's result was
                   a pending expression, and the label only materialised what the
                   other edge had left there. */
                fold_materialize_live(sp, cur, var_count);
                if (tgt >= 0 && tgt <= len && seen[tgt] && loop_back[tgt] >= 0 &&
                    !whale_reconcile_backedge(tgt, snap + (size_t)tgt * state_len,
                                              cur, var_count))
                    { whale_out_line = __LINE__; goto out; }
                int rotate = tgt > pos + sz && tgt <= len && whale_rot_n < 8 &&
                             loop_back[pos + sz] >= tgt && !seen[pos + sz];
                if (rotate && tgt < len && pc[tgt] == OP_for_of_next &&
                    !whale_park_iterator_locals(pos + sz, var_count, cur, loc_slot))
                    { whale_out_line = __LINE__; goto out; }
                fm = fold_mark();
                wk(JS_WK_GOTO); wt_slot("L", tgt); wt(';');
                fold_commit(fm);
                unreachable = 1;
                /* A loop the bytecode opens with a forward goto over its own body
                   cannot be emitted in bytecode order. `for (v of arr)` is exactly
                   that shape:

                       for_of_start; goto cont; body: put_loc; ...;
                       cont: for_of_next; if_false body

                   The body's only incoming edge is the back edge, which the scan
                   has not reached yet - so at the body's first visit the state is
                   the dead code after the goto, dead_edge suppresses the snapshot
                   write, and put_loc then has no type for its operand and refuses
                   the whole function.

                   Emit the continuation first, and the body when the back edge
                   that reaches it is emitted (see the top of this loop). */
                if (rotate) {
                    whale_rot_body[whale_rot_n] = pos + sz;
                    whale_rot_cont[whale_rot_n] = tgt;
                    whale_rot_inbody[whale_rot_n] = 0;
                    whale_rot_n++;
                    /* The goto's own edge into tgt is a live one: write its
                       snapshot and clear `unreachable`, or the target would be
                       read as dead code and its state restored from the zeroed
                       snapshot instead of from this edge. */
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[tgt] = 1;
                    memcpy(snap + (size_t)tgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                    unreachable = 0;
                    pos = tgt;
                    continue;
                }
                if ((tgt >= 0) && (tgt <= len) && (!seen[tgt])) {
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[tgt] = 1;
                    memcpy(snap + (size_t)tgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                }
            }
            break;

        /* ---- finally blocks ----------------------------------------------------
           `gosub L` runs the finally body at L and comes back to the instruction
           after the gosub; `ret` is the end of that body. The interpreter carries
           the return address as a JS int on the operand stack, which is a value
           this generator has no representation for - so each gosub site gets a
           compile-time id in `_gs` and `ret` dispatches on it. The stack depth
           still has to move the way the interpreter's does, because the bytecode
           after a gosub (`drop`) was written against that: gosub pushes one, ret
           pops one. */
        case OP_gosub:
            {
                int gtgt = pos + 1 + (int32_t)whale_get_u32(pc + pos + 1);
                int gret = pos + sz;
                int gid = -1, k, fm;

                if (gtgt < 0 || gtgt > len || gret > len)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                for (k = 0; k < whale_gs_n; k++)
                    if (whale_gs_pos[k] == pos) { gid = k; break; }
                if (gid < 0) {
                    if (whale_gs_n >= WHALE_GS_MAX)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    gid = whale_gs_n;
                    whale_gs_pos[gid] = pos;
                    whale_gs_tgt[gid] = gtgt;
                    whale_gs_ret[gid] = gret;
                    whale_gs_n++;
                }
                fold_materialize_live(sp, cur, var_count);
                whale_comma_close();
                fm = fold_mark();
                wt_id("_gs"); wt('='); wt_int(gid); wt(';');
                wk(JS_WK_GOTO); wt_slot("L", gtgt); wt(';');
                fold_commit(fm);
                cur[var_count + sp] = WHALE_T_ICONST;
                sp++;
                if (!seen[gtgt]) {
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[gtgt] = 1;
                    memcpy(snap + (size_t)gtgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                }
                /* The return point is reached after `ret` popped the address the
                   interpreter pushed, so its depth is the one from before it. */
                sp--;
                if (!seen[gret]) {
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[gret] = 1;
                    memcpy(snap + (size_t)gret * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                }
                unreachable = 1;
            }
            break;
        case OP_ret:
            {
                int k, fm;

                if (sp < 1)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                sp--;
                fold_materialize_live(sp, cur, var_count);
                whale_comma_close();
                fm = fold_mark();
                for (k = 0; k < whale_gs_n; k++) {
                    wk(JS_WK_IF); wt('('); wt_id("_gs"); wt_op(JS_OP_EQ);
                    wt_int(k); wt(')');
                    wk(JS_WK_GOTO); wt_slot("L", whale_gs_ret[k]); wt(';');
                }
                /* No site matches: the id was never set by a gosub this unit
                   emitted, so the frame cannot be continued. */
                wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';');
                wk(JS_WK_RETURN); wt_int(0); wt(';');
                fold_commit(fm);
                unreachable = 1;
            }
            break;

        /* ---- exceptions -------------------------------------------------------
           The handler is a compile-time stack: `catch` says where it goes and
           `nip_catch` says when it stops being active. Nothing here touches the
           normal path - a thrown value is the only thing that ever consults it. */
        case OP_catch:
            {
                int tgt = pos + 1 + (int32_t)whale_get_u32(pc + pos + 1);

                if (whale_catch_depth >= WHALE_CATCH_MAX)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                whale_handlers[whale_catch_depth].target = tgt;
                /* The catch block expects the exception value where it begins. On
                   the path that reaches it without throwing, that is undefined; the
                   throw path overwrites the same slot with the real value. */
                if (whale_objs >= WHALE_CALL_BASE)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int os = whale_objs++;
                    int fm = fold_mark();

                    wt_id("JS_WhaleObjSlotUndef"); wt('('); wt_id("ctx"); wt(',');
                    wt_int(os); wt(')'); wt(';');
                    /* The initialization is a statement. The slot itself is
                       the value, including on the handler's incoming edge. */
                    fold_commit(fm);
                    fold_forget(sp);
                    cur[var_count + sp] = WHALE_VAL_T(os);
                    whale_handlers[whale_catch_depth].slot = os;
                }
                whale_catch_depth++;
                /* A function with a handler must never be memoised. The memo is
                   keyed on the arguments alone and stores the value the body
                   returned - but a body that can throw may return through its
                   `try` on one call and throw on the next, and the two are
                   indistinguishable to a key of arguments. Measured: a pure
                   function whose call always threw still memoised the try's
                   `return 111`, and every later call with that argument replayed
                   111 without running the body at all. Clearing the flag here
                   (and at OP_throw) keeps such a function out of the table. */
                whale_gen_pure = 0;
                sp++;
                /* The handler is a jump target reached by an exception, not by
                   a branch - so nothing else records its entry state, and the
                   linear scan would snapshot whatever `sp` the dead code after
                   the `goto` happens to leave (0 here, because the try body
                   dropped its completion value). The handler then began with an
                   empty stack and its first `put_loc` bailed the function.

                   The interpreter's rule is the one to mirror: on a throw the
                   stack unwinds to the depth that was current at `catch`, with
                   the exception value in the catch slot. That is exactly `sp`
                   after the push above, and cur[] already has the slot typed.
                   Record it here, before the try body can change anything. */
                if ((tgt >= 0) && (tgt <= len) && !seen[tgt]) {
                    cur[state_len - 1] = (whale_ty_t)sp;
                    seen[tgt] = 1;
                    memcpy(snap + (size_t)tgt * state_len, cur, (size_t)state_len * sizeof(whale_ty_t));
                }
            }
            break;
        case OP_nip_catch:
            if (whale_catch_depth <= 0)
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            whale_catch_depth--;
            /* pops two, pushes one: the exception goes, the value that was above it
               drops into its place. Just decrementing `sp` leaves the exception in
               the slot the code above reads - which is how `return x*2` inside a
               `try` came back as the catch block's undefined. */
            if (sp < 2)
                { WHALE_STEP_INSTEAD_OF_BAILING(); }
            cur[var_count + sp - 2] = cur[var_count + sp - 1];
            whale_vexpr[sp - 2] = whale_vexpr[sp - 1];
            whale_vmat[sp - 2] = whale_vmat[sp - 1];
            /* the name travels with the value: a materialised slot's vmat says
               "read whale_vname[k]", and a stale name there reads a different
               variable (see the OP_dup arm). */
            whale_vname[sp - 2] = whale_vname[sp - 1];
            sp--;
            break;
        case OP_throw:
            {
                /* A function that can throw must not be memoised - see OP_catch.
                   This covers the `try { ... } catch (e) { throw ... }` shape,
                   where the handler itself is the thrower. */
                whale_gen_pure = 0;

                ta = cur[var_count + sp - 1];
                if (!WHALE_IS_VAL(ta) && !WHALE_IS_OBJ(ta) && !whale_type_is_num(ta))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                {
                    int fm = fold_mark();

                    if (WHALE_IS_VAL(ta) || WHALE_IS_OBJ(ta)) {
                        /* the slot holds the value; JS_WhaleObjGet duplicates it */
                        wt_id("JS_WhaleThrow"); wt('('); wt_id("ctx"); wt(',');
                        wt_id("JS_WhaleObjGet"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_IS_VAL(ta) ? WHALE_VAL_SLOT(ta) : WHALE_OBJ_SLOT(ta));
                        wt(')'); wt(')'); wt(';');
                    } else {
                        wt_id("JS_WhaleThrow"); wt('('); wt_id("ctx"); wt(',');
                        wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(',');
                        fold_inline(sp - 1); wt(')'); wt(')'); wt(';');
                    }
                    whale_emit_pending_exception(handler);
                    fold_commit(fm);
                }
                unreachable = 1;
                sp--;
            }
            break;
        /* `return;` and the empty body. It pushes nothing, so there is no value
           to lower - just the return itself. Refusing this opcode (it used to
           fall through to the default step path, which classifies every return
           as control flow) meant the single most common callback shape in
           front-end code never compiled: every `() => {}`, every empty
           lifecycle method, every placeholder handler. */
        case OP_return_undef:
        case OP_return_async:
            {
                int fm;

                /* OP_return_async (1 pop, 1 push) is emitted as the last
                   instruction of any function whose func_kind is not NORMAL -
                   and the top-level script of a *module* is exactly that
                   (`fd->func_kind = JS_FUNC_ASYNC` whenever a module is
                   parsed, quickjs.c:42807). That is why every perftest case's
                   <eval> was refused: not one of those scripts is async, but
                   all of them are top-level module code.

                   The interpreter treats it as `done_generator` with
                   JS_UNDEFINED (quickjs.c:25353), i.e. the same result as
                   OP_return_undef - except that it pops the value the script
                   ended with. So: drop that value, then behave exactly like
                   `return;`.

                   A script that actually suspends cannot be compiled by
                   mistake: `await` and `yield` are separate opcodes, they land
                   in the default arm, and the step path refuses to carry
                   control flow - so the whole function stays interpreted. */
                if (op == OP_return_async && sp > 0)
                    sp--;
                fm = fold_mark();
                whale_comma_close();
                if (ret_mixed) {
                    /* Both result kinds travel through ret_obj, so this arm and
                       the value arm agree on one channel. */
                    ret_is_undef = 1;
                    whale_ret_obj = 1;
                    wt('*'); wt_id("ret_obj"); wt('='); wt_id("JS_WhaleUndefined"); wt('(');
                    wt_id("ctx"); wt(')'); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    unreachable = 1;
                    break;
                }
                if (whale_ret_obj || ret_is_bool != -1)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); } /* mixed return shapes */
                ret_is_undef = 1;
                /* core's result is a double and the entry wrapper boxes it, so
                   the undefined cannot travel that way. The wrapper's
                   ret_is_undef tail returns JS_WhaleUndefined itself; core only
                   has to report "no deopt". Deliberately not routed through
                   ret_obj: that flag also means "can return an object", which
                   would turn off the numeric fast entry for a function that has
                   no result at all. */
                wk(JS_WK_RETURN); wt_int(0); wt(';');
                fold_commit(fm);
                unreachable = 1;
            }
            break;
        case OP_return:
            {
                int fm;

                t = cur[var_count + sp - 1];
                if (whale_dbg_env("WHALE_OP_DBG"))
                    fprintf(stderr, "[ret] pos=%d sp=%d t=%d num=%d\n",
                            pos, sp, t, whale_type_is_num(t));
                /* `return undefined`: OP_undefined saw this return coming and
                   parked nothing. Same result as `return;`, so take that arm -
                   and it has to be this arm, not the numeric one, because
                   there is no value on the stack to emit. */
                if (whale_undef_ret && t == WHALE_T_UNKNOWN) {
                    whale_undef_ret = 0;
                    sp--;
                    fm = fold_mark();
                    whale_comma_close();
                    if (ret_mixed) {
                        ret_is_undef = 1;
                        whale_ret_obj = 1;
                        wt('*'); wt_id("ret_obj"); wt('=');
                        wt_id("JS_WhaleUndefined"); wt('('); wt_id("ctx"); wt(')');
                        wt(';');
                    } else {
                        if (whale_ret_obj || ret_is_bool != -1)
                            { WHALE_STEP_INSTEAD_OF_BAILING(); }
                        ret_is_undef = 1;
                    }
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    unreachable = 1;
                    break;
                }
                /* Mixed shapes (see ret_mixed): every result leaves through
                   ret_obj so a `return;` arm and this one can coexist.
                   The type test comes first: a value this ABI cannot box has to
                   be refused before any token is emitted, because a committed
                   statement cannot be taken back. */
                if (ret_mixed) {
                    if (!WHALE_IS_OBJLIKE(t) && t != WHALE_T_BOOL &&
                        !whale_type_is_num(t))
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    fm = fold_mark();
                    whale_comma_close();
                    wt('*'); wt_id("ret_obj"); wt('=');
                    if (WHALE_IS_OBJLIKE(t)) {
                        wt_id("JS_WhaleObjGet"); wt('('); wt_id("ctx"); wt(',');
                        wt_int(WHALE_SLOT(t)); wt(')');
                    } else if (t == WHALE_T_BOOL) {
                        wt_id("JS_WhaleNewBool"); wt('('); wt_id("ctx"); wt(',');
                        wt('('); fold_inline(sp - 1); wt(')');
                        wt_op(JS_OP_NE); wt_int(0); wt(')');
                    } else {
                        wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(',');
                        fold_inline(sp - 1); wt(')');
                    }
                    wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    whale_ret_obj = 1;
                    unreachable = 1;
                    break;
                }
                if (WHALE_IS_OBJLIKE(t)) {
                    /* The slot holds the reference; hand a duplicate of it to
                       the caller through ret_obj so the two do not compete for
                       the same reference count. A function that returns both a
                       number and an object is refused - one return shape only.

                       WHALE_T_VAL belongs here because that is what a general
                       call's result is: `var v = f(); return v;` parks the
                       result in a slot as an opaque value, and refusing it here
                       is what made every function that returns a call's result
                       fall back to the interpreter.

                       WHALE_T_STRUCT belongs here for the same reason, and it was
                       spelled out as an enumeration of the other three instead of
                       a predicate, which is how it came to be missing: an object
                       this function laid out is still an object. `setField` in
                       immutable_update is `return { a: o.a, ... }`, and refusing
                       it left every caller of it on the interpreter. The slot is
                       encoded the same way for all four, so WHALE_OBJ_SLOT reads
                       it - and JS_WhaleObjGet hands the object back out of it. */
                    if (ret_is_bool != -1)
                        { WHALE_STEP_INSTEAD_OF_BAILING(); }
                    whale_ret_obj = 1;
                    fm = fold_mark();
                    wt('*'); wt_id("ret_obj"); wt('='); wt_id("JS_WhaleObjGet"); wt('(');
                    wt_id("ctx"); wt(','); wt_int(WHALE_SLOT(t)); wt(')'); wt(';');
                    wk(JS_WK_RETURN); wt_int(0); wt(';');
                    fold_commit(fm);
                    unreachable = 1;
                    break;
                }
                if (!whale_type_is_num(t))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); }
                if (whale_ret_obj)
                    { WHALE_STEP_INSTEAD_OF_BAILING(); } /* a numeric return after an object one: mixed */
                if (ret_is_bool == -1)
                    ret_is_bool = (t == WHALE_T_BOOL);
                else if (ret_is_bool != (t == WHALE_T_BOOL))
                    { WHALE_STEP_INSTEAD_OF_BAILING(); } /* mixed number/boolean returns: not our shape */
                fm = fold_mark();
                /* the return closes any open store sequence first. */
                whale_comma_close();
                wk(JS_WK_RETURN); fold_inline(sp - 1); wt(';');
                fold_commit(fm);
                unreachable = 1;
            }
            break;
        default:
            /* Nothing here lowers this opcode. Hand the single instruction to
               the engine and keep the rest of the function native - see
               whale_step_emit. If even that cannot carry it, this function
               keeps interpreting, as before. */
            if (whale_step_emit(pc[pos], pos, &sp, cur, var_count, stack_size, handler))
                break;
            if (getenv("WHALE_JIT_DUMP"))
                fprintf(stderr, "[bail] pos=%d op=%d (%s) sp=%d\n",
                        pos, pc[pos], whale_op_name((int)pc[pos]), sp);
            { whale_out_line = __LINE__; goto out; } /* anything else: keep interpreting */
        }
        whale_next_op:
        if (whale_gen_too_many_names)
            { whale_out_line = __LINE__; goto out; }
        if (whale_dbg_env("WHALE_SLOT_DBG") && whale_objs != whale_objs_prev) {
            fprintf(stderr, "  [alloc] pos=%d op=%d (%s) objs %d -> %d\n",
                    pos, (int)pc[pos], whale_op_name((int)pc[pos]),
                    whale_objs_prev, whale_objs);
            whale_objs_prev = whale_objs;
        }
        pos += sz;

        /* the back edge of the innermost open loop closes its buffer. `pos`
           already advanced past the jump, so compare against where it was
           (`pos - sz` is the jump itself). Comparing `pos` itself never
           fires (a 2-byte goto leaves pos 2 past the back edge) - which used
           to leave every loop buffer open until end of function, silently
           disabling anything that reads a closed body (unrolling). */
        if (whale_loop_depth > 0 &&
            pos - sz == whale_loops[whale_loop_depth - 1].back_pos)
            loop_end();
    }

    /* a loop without a back edge (a `for(;;)` whose exit is a throw, say) would
       leave its buffer open - flush whatever is left before committing */
    while (whale_loop_depth > 0)
        loop_end();
    /* function end closes any open store sequence. */
    whale_comma_close();

    /* Numeric-leaf shape: what a fast entry can be built for. Every argument
       travels as a double (args_obj/args_arr clear), the function never parks an
       object, never calls, has no closure state, and returns a number. Its
       wrapper then only unboxes, calls the core, and boxes - all of which the
       caller of a helper already has in registers. Decided here, before the
       epilogue, because the entry below is emitted as part of it. */
    /* Self-recursion is allowed: the entry now takes the closure cell area,
       so the core's `get_var_ref` prologue has what it needs. What is still
       refused is a closure slot read or written as a VALUE (var_ref_val /
       var_ref_rw): that path materialises a real JSValue, which this ABI has
       no room for. fib is the shape this is for - `fib(n-1) + fib(n-2)` used
       to take the full wrapper (unbox, self-check, core, box) on every one of
       its ~390k calls. */
    whale_gen_nat = whale_objs_hi == 0 &&
                    var_ref_val[0] == 0 && var_ref_val[1] == 0 &&
                    var_ref_val[2] == 0 && var_ref_val[3] == 0 &&
                    !whale_ret_obj && ret_is_bool != 1 && !whale_has_array &&
                    !ret_is_undef && !ret_mixed;   /* its result is not a double */
    if (whale_gen_nat) {
        int k;
        for (k = 0; k < arg_count; k++)
            if (args_obj[k] || args_arr[k])
                whale_gen_nat = 0;
    }

    /* The epilogue and the whole engine entry are structural, so they are
       committed as one block rather than folded. */
    tail_mark = fold_mark();
    wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_int(0); wt(';');
    wt('}');
    if (offline_start) {
        /* Just the arithmetic core, with no wrapper, dispatch id or host
           declarations. Its caller will guard the unboxed argument vector. */
        fold_commit(tail_mark);
        *offline_start = core_out_save;
        ret = whale_gen_nat && !whale_core_is_native && !JS_WhaleTokSinkOverflowed();
        goto out;
    }
    /* The core's text is complete here. When the direct emitter produced it as
       machine code, TCC has nothing to compile for it - drop the whole
       function, signature and all. It ran anyway because the same walk is what
       fills in every fact the wrapper below is built from.

       Two things have to happen before the output length moves: the comma
       sequence is closed (it owns a range of `go_tok` that is about to be
       discarded), and the epilogue sitting in the fold sink is truncated away
       (it was emitted just above, and would otherwise be committed in front of
       the wrapper as a stray `*deopt = 1;`). tail_mark restarts the sink so the
       wrapper builds from an empty workspace. */
    if (whale_core_is_native) {
        whale_comma_close();
        JS_WhaleTokSinkTruncate(tail_mark);
        go_len = core_out_save;
        whale_out_tok = go_tok;
        whale_out_num = go_num;
        whale_out_len = &go_len;
        whale_out_cap = &go_cap;
        whale_out_owner = 0;
        whale_vserial = 0;
        whale_vpin_next = 0;
        memset(whale_vname, 0, sizeof(whale_vname));
        memset(whale_vmat, 0, (stack_size + WHALE_INLINE_EXTRA) * sizeof(*whale_vmat));
        tail_mark = fold_mark();
        /* Declare the dispatcher now, in the wrapper's part of the stream.
           The prototype has to precede its use, and everything above this
           point was discarded with the core. */
        wk(JS_WK_EXTERN); wk(JS_WK_DOUBLE); wt_id("whale_wwx64_call"); wt('(');
            wk(JS_WK_INT); wt_id("id"); wt(',');
            wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(',');
            wt_id("JSValue"); wt('*'); wt_id("args"); wt(',');
            wk(JS_WK_DOUBLE); wt('*'); wt_id("An"); wt(',');
            wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(',');
            wt_id("JSValue"); wt('*'); wt_id("ret_obj"); wt(',');
            wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(')'); wt(';');
        fold_commit(tail_mark);
        tail_mark = fold_mark();
    }
    /* Numeric-leaf entry ("no-stack" ABI): a function whose arguments and result
       are all plain numbers needs neither a JSValue frame nor the boxing wrapper.
       The caller hands it a double array and gets a double back, with one flag
       for "deopt". Emitted only for such functions (see whale_gen_nat); the
       address is registered as a host symbol when a call site wants it. */
    if (whale_gen_nat) {
        wk(JS_WK_DOUBLE); wt_id(whale_nat_name); wt('('); wk(JS_WK_VOID); wt('*'); wt_id("ctx");
        wt(','); wk(JS_WK_DOUBLE); wt('*'); wt_id("An"); wt(',');
        wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(',');
        /* The closure cell area. A self-recursive function needs it (its
           `get_var_ref` prologue reads the cell to prove the call target),
           and passing it costs one register - the entry itself still does no
           frame setup, no unboxing and no boxing, which is the whole point. */
        wk(JS_WK_VOID); wt('*'); wt_id("var_refs"); wt(',');
        /* The callee's own JSValue, for the identity check below. The wrapper
           has always taken it; this entry did not, and that was the bug: a
           function compiled under the "the closure slot is me" reading calls
           its own core for what is really a captured helper, and only the
           identity check can tell the two apart. Without it here, the nat
           path ran that core unguarded and recursed into itself forever.
           Measured: `a -> b -> c` (b inlines a) died with a stack overflow
           after ~100 outer-loop iterations while every two-level chain was
           fine. */
        wt_id("JSValue"); wt_id("whale_self"); wt(')'); wt('{');
        if (whale_gen_self_ref) {
            /* Same check, same deopt code as the wrapper's prologue. Returning
               *deopt = 3 is what makes the caller fall back to the wrapper,
               which switches to the other reading - the one that calls the
               captured helper for real. */
            int k;

            for (k = 0; k < WHALE_VR_MAX; k++) {
                if (!var_ref_used[k])
                    continue;
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefIsSelf"); wt('(');
                wt_id("ctx"); wt(','); wt_id("var_refs"); wt(','); wt_int(k); wt(',');
                wt_id("whale_self"); wt(')'); wt(')'); wt('{');
                wt('*'); wt_id("deopt"); wt('='); wt_int(3); wt(';');
                wk(JS_WK_RETURN); wt_int(0); wt(';'); wt('}');
            }
            if (whale_dbg_env("WHALE_JIT_DUMP"))
                fprintf(stderr, "[nat] self-guard emitted (%u slots)\n",
                        (unsigned)whale_gen_self_ref);
        }
        if (getenv("WHALE_CORE_RET")) {
            wk(JS_WK_DOUBLE); wt_id("_wcr"); wt(';');
            wt_id("_wcr"); wt('=');
            if (whale_core_is_native) {
                wt_id("whale_wwx64_call"); wt('('); wt_int(whale_core_native_id);
                wt(','); wt_id("ctx"); wt(','); wt_int(0); wt(','); wt_id("An"); wt(',');
                wt_id("deopt"); wt(','); wt_int(0); wt(','); wt_id("var_refs"); wt(')');
            } else {
                wt_id(whale_core_name); wt('('); wt_id("ctx"); wt(','); wt_int(0);
                wt(','); wt_id("An"); wt(','); wt_id("deopt"); wt(','); wt_int(0);
                wt(','); wt_id("var_refs"); wt(')');
            }
            wt(';');
            wt_id("JS_WhaleCoreRet"); wt('('); wt_id("ctx"); wt(',');
            wt_int(whale_jit_seq); wt(','); wt_id("_wcr"); wt(')'); wt(';');
            wk(JS_WK_RETURN); wt_id("_wcr"); wt(';');
        } else {
        wk(JS_WK_RETURN);
        if (whale_core_is_native) {
            wt_id("whale_wwx64_call"); wt('('); wt_int(whale_core_native_id);
            wt(','); wt_id("ctx"); wt(','); wt_int(0); wt(','); wt_id("An"); wt(',');
            wt_id("deopt"); wt(','); wt_int(0); wt(','); wt_id("var_refs"); wt(')');
        } else {
            wt_id(whale_core_name); wt('('); wt_id("ctx"); wt(','); wt_int(0);
            wt(','); wt_id("An"); wt(','); wt_id("deopt"); wt(','); wt_int(0);
            wt(','); wt_id("var_refs"); wt(')');
        }
        wt(';');
        }
        wt('}');
    }
    /* engine entry: unbox the arguments once, run core, box the result */
    wt_id("JSValue"); wt_id(whale_entry_name); wt('('); wk(JS_WK_VOID); wt('*'); wt_id("ctx"); wt(','); wt_id("JSValue"); wt('*'); wt_id("args"); wt(','); wt_id("JSValue"); wt('*'); wt_id("var_buf"); wt(','); wk(JS_WK_INT); wt('*'); wt_id("deopt"); wt(','); wt_id("JSValue"); wt_id("whale_self"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("whale_entry"); wt(','); wk(JS_WK_VOID); wt('*'); wt_id("whale_var_refs"); wt(')'); wt('{');
    wk(JS_WK_DOUBLE); wt_id("An"); wt('['); wt_int(arg_count > 0 ? arg_count : 1); wt(']'); wt(';');
    wk(JS_WK_DOUBLE); wt_id("_r"); wt(';'); wt_id("JSValue"); wt_id("_ret"); wt(';');
    /* A parked JSValue can itself be undefined. Only an internal tag can
       distinguish an unwritten result from that observable return value. */
    wt_id("_ret"); wt('.'); wt_id("tag"); wt('='); wt_int(JS_TAG_UNINITIALIZED); wt(';');
    /* On any failure set *deopt and return 0: the caller checks the flag first
       and interprets the frame itself, so the returned JSValue is discarded.
       That keeps JS_EXCEPTION (a macro with no linkable address) out of the
       generated code entirely.

       The argument guards write 4, not 1: they run before the body has touched
       anything, so a caller may re-run this very frame on another version of
       the function (the conservative one) instead of interpreting it. 1 stays
       for everything that may already have committed a side effect. */
    wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleCheckStack"); wt('('); wt_id("ctx"); wt(')'); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(1); wt(';'); wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_int(0); wt(')'); wt(';'); wt('}');
#ifdef WHALE_DEBUG
    {
        /* ---- object-slot self test (WHALE_OBJ_TEST=<arg index>) -----------
           Park the argument in a JIT object slot, force a full GC, and return
           its .length. This exists to prove the slot mechanism: if the frame's
           live range did not really cover the slots, the collection below frees
           the array and this reads freed memory instead of a length. Only built
           when the variable is set, so normal code is untouched. */
        const char *ots = getenv("WHALE_OBJ_TEST");
        int oti = ots ? atoi(ots) : -1;

        if (oti >= 0 && oti < arg_count) {
            wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(',');
            wt('('); wk(JS_WK_DOUBLE); wt(')'); wt_id("JS_WhaleObjProbeFrom"); wt('(');
            wt_id("ctx"); wt(','); wt_id("args"); wt('['); wt_int(oti); wt(']'); wt(')');
            wt(')'); wt(';');
        }
    }
#endif
    for (i = 0; i < arg_count; i++) {
        if (!args_used[i])
            continue;
        if (arg_obj_slot[i] >= 0) {
            /* travels as an object (or a packed array), so it is not unboxed
               as a number. An argument the body indexes is bound as an array,
               which checks the class as well - a wrong guess only deopts. */
            if (args_arr[i]) {
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArrBind"); wt('('); wt_id("ctx"); wt(',');
                wt_int(arg_obj_slot[i]); wt(','); wt_id("args"); wt(','); wt_int(i); wt(')'); wt(')');
            } else if (args_val[i] && !args_obj[i]) {
                /* stored into a field as its value: any tag is legal */
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArgGetVal"); wt('('); wt_id("ctx"); wt(',');
                wt_id("args"); wt('['); wt_int(i); wt(']'); wt(','); wt_int(arg_obj_slot[i]); wt(')'); wt(')');
            } else {
                wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleArgGetObj"); wt('('); wt_id("ctx"); wt(',');
                wt_id("args"); wt('['); wt_int(i); wt(']'); wt(','); wt_int(arg_obj_slot[i]); wt(')'); wt(')');
            }
            wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(4); wt(';');
            wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_int(0); wt(')'); wt(';'); wt('}');
            continue;
        }
        wk(JS_WK_IF); wt('('); wt('!'); wt_id("whale_jit_unbox_num"); wt('('); wt_id("ctx"); wt(','); wt_id("args"); wt('['); wt_int(i); wt(']'); wt(','); wt('&'); wt_id("An"); wt('['); wt_int(i); wt(']'); wt(')'); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(4); wt(';'); wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_int(0); wt(')'); wt(';'); wt('}');
    }
    /* closure slots we rely on must be this very function (once per entry;
       the closure cannot change during the call, so recursion need not re-check) */
    for (i = 0; i < 4; i++) {
        if (var_ref_used[i]) {
            wk(JS_WK_IF); wt('('); wt('!'); wt_id("JS_WhaleVarRefIsSelf"); wt('('); wt_id("ctx"); wt(','); wt_id("whale_var_refs"); wt(','); wt_int(i); wt(','); wt_id("whale_self"); wt(')'); wt(')'); wt('{'); wt('*'); wt_id("deopt"); wt('='); wt_int(3); wt(';'); wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_int(0); wt(')'); wt(';'); wt('}');
        }
    }
    wt_id("_r"); wt('='); wt_core_call("ctx", "args", "An", "deopt", "_ret", "whale_var_refs", 1u << 4); wt(';');
    /* Report how the call ended, before the flag is acted on. A non-zero flag here
       means the caller drops this result and interprets the frame, so a function
       that always reports one is compiled but never run - see JS_WhaleDeoptNote. */
    wt_id("JS_WhaleDeoptNote"); wt('('); wt_id("ctx"); wt(','); wt('*'); wt_id("deopt"); wt(')'); wt(';');
    if (getenv("WHALE_CORE_RET")) {
        /* The value the core produced, before any deopt or boxing decision. */
        wt_id("JS_WhaleCoreRet"); wt('('); wt_id("ctx"); wt(',');
        wt_int(whale_jit_seq); wt(','); wt_id("_r"); wt(')'); wt(';');
    }
    /* *deopt == 2 is not "reinterpret this frame", it is "a host call inside
       the compiled body threw". The exception is already pending in ctx and the
       callee must not run a second time - it is exactly the kind of thing (a
       DOM mutation) that is not safe to repeat - so hand the exception back.
       Clearing the flag keeps the engine's deopt path out of it. */
    wk(JS_WK_IF); wt('('); wt('*'); wt_id("deopt"); wt_op(JS_OP_EQ); wt_int(2); wt(')'); wt('{');
    wt('*'); wt_id("deopt"); wt('='); wt_int(0); wt(';'); wk(JS_WK_RETURN); wt_id("JS_WhaleExceptionValue"); wt('('); wt_id("ctx"); wt(')'); wt(';'); wt('}');
    wk(JS_WK_IF); wt('('); wt('*'); wt_id("deopt"); wt(')'); wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_int(0); wt(')'); wt(';');
    /* An array or object result came back through ret_obj instead. Only a
       function that can actually return one gets the check - a numeric one
       should not pay a comparison per call.
       A bare `return;` is its own case: core returns 0 and the value is always
       undefined, so neither the tag test nor the boxing applies.
       Mixed shapes always write the result through _ret. */
    if (ret_mixed) {
        wk(JS_WK_RETURN); wt_id("_ret"); wt(';');
    } else if (ret_is_undef) {
        wk(JS_WK_RETURN); wt_id("JS_WhaleUndefined"); wt('('); wt_id("ctx"); wt(')'); wt(';');
    } else {
        if (whale_ret_obj) {
            wk(JS_WK_IF); wt('('); wt_id("_ret"); wt('.'); wt_id("tag");
            wt_op(JS_OP_NE); wt_int(JS_TAG_UNINITIALIZED); wt(')');
            wk(JS_WK_RETURN); wt_id("_ret"); wt(';');
        }
        if (ret_is_bool == 1) {
            wk(JS_WK_RETURN); wt_id("JS_WhaleNewBool"); wt('('); wt_id("ctx"); wt(','); wt_id("_r"); wt_op(JS_OP_NE); wt_int(0); wt(')'); wt(';');
        } else {
            wk(JS_WK_RETURN); wt_id("whale_jit_box_num"); wt('('); wt_id("ctx"); wt(','); wt_id("_r"); wt(')'); wt(';');
        }
    }
    wt('}');
    fold_commit(tail_mark);
    /* A truncated stream is not a stream: tokens are missing from the middle of
       an expression, so the C the parser sees does not mean what was generated
       (WhaleNode got "label 'L35' used but not defined" out of exactly this).
       Refuse the function instead - the interpreter runs it correctly. */
    if (JS_WhaleTokSinkOverflowed()) {
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale jit: %s ran out of token workspace, refusing\n",
                    whale_core_name);
        { whale_out_line = __LINE__; goto out; }
    }
    /* hand the linearised stream to the parser */
    JS_WhaleTokCommit(go_tok, go_num, go_len);
    ret = 1; /* every opcode lowered successfully */
    if (whale_objs > whale_objs_hi)
        whale_objs_hi = whale_objs;
    whale_gen_objs = whale_objs_hi;
  out:
    if (!ret && whale_dbg_env("WHALE_JIT_DUMP")) {
        int bad = (pos < len) ? pc[pos] : -1;
        int k;

        fprintf(stderr, "whale jit: gen gave up at pos=%d op=%d (%s) bail=%d objs=%d\n",
                pos, bad, whale_op_name(bad), whale_out_line, whale_objs);
        if (whale_dbg_env("WHALE_SLOT_DBG")) {
            for (k = 0; k < var_count; k++)
                fprintf(stderr, "  [slotdbg] local %d type=%d slot=%d\n",
                        k, cur ? cur[k] : -1, loc_slot ? loc_slot[k] : -1);
            for (k = 0; k < sp; k++)
                fprintf(stderr, "  [slotdbg] stack %d type=%d\n",
                        k, cur ? cur[var_count + k] : -1);
            for (k = 0; k < WHALE_VR_MAX; k++)
                if (whale_vr_slot[k] >= 0)
                    fprintf(stderr, "  [slotdbg] varref %d slot=%d val=%d rw=%d\n",
                            k, whale_vr_slot[k], var_ref_val[k], var_ref_rw[k]);
            for (k = 0; k < whale_str_n; k++)
                if (whale_str_vslot[k] >= 0)
                    fprintf(stderr, "  [slotdbg] strcol %d slot=%d\n",
                            k, whale_str_vslot[k]);
            if (whale_str_obj_slot >= 0)
                fprintf(stderr, "  [slotdbg] strobj slot=%d\n", whale_str_obj_slot);
        }
    }
    if (targets)
        free(targets);
    if (seen)
        free(seen);
    if (snap)
        free(snap);
    if (cur)
        free(cur);
    if (whale_rot_saved)
        free(whale_rot_saved);
    if (args_used)
        free(args_used);
    if (args_obj)
        free(args_obj);
    if (args_arr)
        free(args_arr);
    free(args_val);
    free(args_num);
    if (args_written)
        free(args_written);
    if (arg_obj_slot)
        free(arg_obj_slot);
    whale_arg_objs = NULL;
    whale_arg_arrs = NULL;
    whale_arg_vals = NULL;
    if (loc_slot)
        free(loc_slot);
    if (loop_back)
        free(loop_back);
    if (whale_loop_trip)
        free(whale_loop_trip);
    if (whale_loop_trip_g)
        free(whale_loop_trip_g);
    if (whale_loop_trip_exit)
        free(whale_loop_trip_exit);
    whale_loop_trip = NULL;
    whale_loop_trip_g = NULL;
    whale_loop_trip_exit = NULL;
    if (whale_loop_memset)
        free(whale_loop_memset);
    whale_loop_memset = NULL;
    if (whale_loop_countrec)
        free(whale_loop_countrec);
    whale_loop_countrec = NULL;
    if (whale_loop_intreg)
        free(whale_loop_intreg);
    whale_loop_intreg = NULL;
    if (whale_loop_reuse)
        free(whale_loop_reuse);
    whale_loop_reuse = NULL;
    if (whale_loop_stable)
        free(whale_loop_stable);
    whale_loop_stable = NULL;
    whale_loop_stable_tab = NULL;
    if (assign_cnt)
        free(assign_cnt);
    if (whale_vexpr)
        free(whale_vexpr);
    if (whale_vmat)
        free(whale_vmat);
    if (whale_lmem)
        free(whale_lmem);
    whale_vexpr = NULL;
    whale_vmat = NULL;
    whale_lmem = NULL;
    if (whale_loop_written)
        free(whale_loop_written);
    whale_loop_written = NULL;
    whale_loop_wn = 0;
    return ret;
}

/* =========================================================================
 * WhaleJS: JIT/AOT backend interface
 *
 * Everything above produces C source for a function; everything here turns that
 * source into a callable entry point. Today the only backend is TinyCC, which
 * compiles in-process into memory. A future AOT path (offline gcc/clang with an
 * on-disk cache, per rules/goal.md) plugs in by implementing this struct and
 * pointing whale_jit_backend at it - no other code has to change.
 * ========================================================================= */

typedef struct JSWhaleJitBackend {
    const char *name;
    /* Returns 1 on success and fills entry_out (the callable) plus handle_out
       (an opaque object that must stay alive as long as the entry is used). */
    int (*compile)(JSContext *ctx, const char *src, void **entry_out, void **handle_out);
    void (*release)(void *handle);
} JSWhaleJitBackend;

/* The generator runs inside JS_WhaleCompileTokens(), after the translation unit
   is open - before that tok_alloc() has no token table to allocate from. */
static JSContext *whale_gen_ctx;

static void whale_gen_cb(void *unused)
{
    (void)unused;
    /* Tell the interface whether the generator produced a complete stream. When
       it bails on an opcode it cannot lower, the tokens emitted so far are a
       truncated function; letting TinyCC parse them would report a bogus syntax
       error, so the interface skips the parse instead. */
    whale_gen_ok = whale_jit_gen(whale_gen_ctx, whale_gen_info, NULL);
}

typedef struct WhaleHostSym {
    const char *name;
    void       *addr;
} WhaleHostSym;

/* The one place that says which host functions generated code may call.
   TinyCC needs this map to resolve them, and a gcc backend needs exactly
   the same map to relocate the undefined symbols in the object file it
   gets back - so it is one table rather than sixty calls. Whether each of
   them also has a prototype in the token stream is a separate question,
   and the one an implicit declaration hides: a name that is registered
   here but never declared there compiles under TinyCC and does not under
   gcc, which is how JS_WhaleDeoptNote stayed missing. */
#define WHALE_HOST_SYM(fn) { #fn, (void *)fn }

/* The Windows stack probe. TCC calls it from any function whose frame reaches a
   page (x86_64-gen.c emits `mov $size,%eax; call __chkstk` instead of a plain
   `sub rsp`), and it does not provide the symbol itself - so a compiled function
   with a large frame failed to link with "undefined symbol '__chkstk'" and fell
   back to the interpreter. WhaleNode carried a copy in its own executable for
   exactly that reason; it belongs here, next to the code that needs it.

   The contract is the Windows one: `rax` holds the number of bytes to probe,
   every page in that range is touched so the guard page is hit before the frame
   is allocated, and `rax` survives. Naked + inline asm because a C prologue
   would clobber exactly the register it must preserve. */
#if defined(_WIN32) && (defined(__x86_64__) || defined(__amd64__))
__attribute__((naked)) static void whale_jit_chkstk(void)
{
    __asm__ __volatile__(
        "push %rcx\n\t"
        "push %rax\n\t"
        "cmp  $0x1000, %rax\n\t"
        "lea  0x18(%rsp), %rcx\n\t"
        "jb   2f\n\t"
        "1:\n\t"
        "sub  $0x1000, %rcx\n\t"
        "orl  $0, (%rcx)\n\t"
        "sub  $0x1000, %rax\n\t"
        "cmp  $0x1000, %rax\n\t"
        "ja   1b\n\t"
        "2:\n\t"
        "sub  %rax, %rcx\n\t"
        "orl  $0, (%rcx)\n\t"
        "pop  %rax\n\t"
        "pop  %rcx\n\t"
        "ret\n\t");
}
#endif

static const WhaleHostSym whale_host_syms[] = {
    WHALE_HOST_SYM(JS_WhaleVarRefIsSelf),
    WHALE_HOST_SYM(JS_WhaleVarRefGetNum),
    WHALE_HOST_SYM(JS_WhaleVarRefCheck),
    WHALE_HOST_SYM(JS_WhaleTypeofKind),
    WHALE_HOST_SYM(JS_WhaleSpecialObject),
    WHALE_HOST_SYM(JS_WhaleSpecialObjectNewTarget),
    WHALE_HOST_SYM(JS_WhaleCheckCtor),
    WHALE_HOST_SYM(JS_WhalePushThis),
    WHALE_HOST_SYM(JS_WhaleArgSetNum),
    WHALE_HOST_SYM(JS_WhaleArgSetVal),
    WHALE_HOST_SYM(JS_WhaleObjSlotIsNil),
    WHALE_HOST_SYM(JS_WhaleCmpValNum),
    WHALE_HOST_SYM(JS_WhaleBitopVal),
    WHALE_HOST_SYM(JS_WhaleTypeofValue),
    WHALE_HOST_SYM(JS_WhaleVarRefSetNum),
    WHALE_HOST_SYM(JS_WhaleVarRefSetVal),
    WHALE_HOST_SYM(JS_WhaleVarRefGetObj),
WHALE_HOST_SYM(JS_WhaleVarRefIsFn),
    WHALE_HOST_SYM(JS_WhaleVarRefPval),
    WHALE_HOST_SYM(JS_WhaleCheckStack),
    WHALE_HOST_SYM(whale_jit_box_num),
    WHALE_HOST_SYM(whale_jit_unbox_num),
    WHALE_HOST_SYM(JS_WhaleNewFloat64),
    WHALE_HOST_SYM(JS_WhaleNewBool),
    WHALE_HOST_SYM(JS_WhaleUndefined),
    WHALE_HOST_SYM(JS_WhaleToInt32),
    WHALE_HOST_SYM(JS_WhaleDeoptNote),
    WHALE_HOST_SYM(JS_WhaleDeoptWhy),
    WHALE_HOST_SYM(JS_WhaleCoreRet),
#ifdef TCC_TARGET_X86_64
    WHALE_HOST_SYM(whale_wwx64_call),
#endif
    WHALE_HOST_SYM(JS_WhaleGetGlobalNum),
    WHALE_HOST_SYM(JS_WhaleObjSlot),
    WHALE_HOST_SYM(JS_WhaleObjGet),
    WHALE_HOST_SYM(JS_WhaleObjProbe),
    WHALE_HOST_SYM(JS_WhaleObjProbeFrom),
    WHALE_HOST_SYM(JS_WhaleGetGlobalObj),
    WHALE_HOST_SYM(JS_WhaleNewU8Array),
    WHALE_HOST_SYM(JS_WhaleTAU8Get),
    WHALE_HOST_SYM(JS_WhaleTAU8Set),
    WHALE_HOST_SYM(JS_WhaleTAU8Ptr),
    WHALE_HOST_SYM(JS_WhaleObjSlotNull),
    WHALE_HOST_SYM(JS_WhaleObjSlotEmptyString),
    WHALE_HOST_SYM(JS_WhaleObjSlotUndef),
    WHALE_HOST_SYM(JS_WhaleTakeException),
    WHALE_HOST_SYM(JS_WhaleThrow),
    WHALE_HOST_SYM(JS_WhaleObjSlotAtom),
    WHALE_HOST_SYM(JS_WhaleObjDefineValue),
    WHALE_HOST_SYM(JS_WhaleObjDefineNull),
    WHALE_HOST_SYM(JS_WhaleObjDefineAtom),
    WHALE_HOST_SYM(JS_WhaleBinopVal),
    WHALE_HOST_SYM(JS_WhaleBinopValNum),
    WHALE_HOST_SYM(JS_WhaleBinopValNumD),
    WHALE_HOST_SYM(JS_WhaleConcatAtomInt),
    WHALE_HOST_SYM(JS_WhaleCpoolSlot),
    WHALE_HOST_SYM(JS_WhaleCpoolClosure),
    WHALE_HOST_SYM(JS_WhaleObjSetName),
    WHALE_HOST_SYM(JS_WhaleCpoolValue),
    WHALE_HOST_SYM(JS_WhaleDefineClass),
    WHALE_HOST_SYM(JS_WhaleDefineMethod),
    WHALE_HOST_SYM(JS_WhaleSetHomeObject),
    WHALE_HOST_SYM(JS_WhaleCloseLoc),
    WHALE_HOST_SYM(JS_WhaleObjToBool),
    WHALE_HOST_SYM(JS_WhaleObjStoreValue),
    WHALE_HOST_SYM(JS_WhaleShapeFields),
    WHALE_HOST_SYM(JS_WhaleObjNew),
    WHALE_HOST_SYM(JS_WhaleObjBuild),
    WHALE_HOST_SYM(JS_WhaleObjBuildStore),
    WHALE_HOST_SYM(JS_WhaleObjShape),
    WHALE_HOST_SYM(JS_WhaleObjFieldPtr),
    WHALE_HOST_SYM(JS_WhaleObjDefineNum),
    WHALE_HOST_SYM(JS_WhaleObjDefineBool),
    WHALE_HOST_SYM(JS_WhaleObjValueNum),
    WHALE_HOST_SYM(JS_WhaleArrPtr),
    WHALE_HOST_SYM(JS_WhaleArrNew),
    WHALE_HOST_SYM(JS_WhaleArrSetNum),
    WHALE_HOST_SYM(JS_WhaleArrSetBool),
    WHALE_HOST_SYM(JS_WhaleArrSetVal),
    WHALE_HOST_SYM(JS_WhaleArrGetVal),
    WHALE_HOST_SYM(JS_WhaleObjFieldNum),
    WHALE_HOST_SYM(JS_WhaleObjFieldVal),
    WHALE_HOST_SYM(JS_WhaleStructNew),
WHALE_HOST_SYM(JS_WhaleStructDataPtr),
    WHALE_HOST_SYM(JS_WhaleStructFieldNum),
    WHALE_HOST_SYM(JS_WhaleStructSetNum),
    WHALE_HOST_SYM(JS_WhaleStructSetBool),
    WHALE_HOST_SYM(JS_WhaleNativeEnsureSlot),
    WHALE_HOST_SYM(JS_WhaleNativeSlotFieldNum),
    WHALE_HOST_SYM(JS_WhaleNativeSlotPutNum),
    WHALE_HOST_SYM(JS_WhaleObjStoreNum),
    WHALE_HOST_SYM(JS_WhaleObjStoreBool),
    WHALE_HOST_SYM(JS_WhaleObjSlotNum),
    WHALE_HOST_SYM(JS_WhaleSlotNum),
    WHALE_HOST_SYM(JS_WhaleObjSlotBool),
    WHALE_HOST_SYM(JS_WhaleObjSlotCopy),
    WHALE_HOST_SYM(JS_WhaleArgGetObj),
    WHALE_HOST_SYM(JS_WhaleArgGetVal),
WHALE_HOST_SYM(JS_WhaleArrBind),
    WHALE_HOST_SYM(JS_WhaleCallValue),
WHALE_HOST_SYM(JS_WhaleCallMethodValue),
    WHALE_HOST_SYM(JS_WhaleCallSelfValue),
    WHALE_HOST_SYM(JS_WhaleConstructSelfValue),
    WHALE_HOST_SYM(JS_WhaleConstructValue),
    WHALE_HOST_SYM(JS_WhaleExceptionValue),
    WHALE_HOST_SYM(JS_WhaleStepPushNum),
    WHALE_HOST_SYM(JS_WhaleStepPushSlot),
    WHALE_HOST_SYM(JS_WhaleStepRun),
    WHALE_HOST_SYM(JS_WhaleStepOutIsNum),
    WHALE_HOST_SYM(JS_WhaleStepOutNum),
    WHALE_HOST_SYM(JS_WhaleStepOutSlot),
    WHALE_HOST_SYM(JS_WhaleStepOutIsBool),
    WHALE_HOST_SYM(JS_WhaleStepOutBool),
    WHALE_HOST_SYM(JS_WhaleStepClear),
    /* libc/libm the generated code may call. Registered as host symbols so the
       JIT needs no TCC runtime archive and no CRT .def files at all: the only
       externals the generated C references are these few, and everything else
       it calls is a JS_Whale or whale_jit_ wrapper (also host symbols). */
    { "memset",  (void *)memset },
    { "memmove", (void *)memmove },
    { "memcpy",  (void *)memcpy },
    { "memcmp",  (void *)memcmp },
    { "strlen",  (void *)strlen },
    { "fmod",    (void *)fmod },
    { "floor",   (void *)floor },
    { "fabs",    (void *)fabs },
    { "sqrt",    (void *)sqrt },
    /* libgcc-style 64-bit helpers, compiled into this library from
       src/tcc/lib/libtcc1.c (TinyCC's runtime library). That file implements
       the div/mod/shift helpers only in its 32-bit x86 block (i386 has no
       hardware 64-bit divide); x86_64 and arm64 do those natively, and 32-bit
       ARM routes them through its __aeabi_* helpers. The float<->int
       conversions above are portable and exist everywhere. */
    { "__floatundidf",  (void *)__floatundidf },
    { "__fixunsdfdi",   (void *)__fixunsdfdi },
    { "__fixdfdi",      (void *)__fixdfdi },
    { "__floatundisf",  (void *)__floatundisf },
    { "__fixunssfdi",   (void *)__fixunssfdi },
    { "__fixsfdi",      (void *)__fixsfdi },
#if defined(__i386__)
    { "__divdi3",       (void *)__divdi3 },
    { "__moddi3",       (void *)__moddi3 },
    { "__udivdi3",      (void *)__udivdi3 },
    { "__umoddi3",      (void *)__umoddi3 },
    { "__ashldi3",      (void *)__ashldi3 },
    { "__ashrdi3",      (void *)__ashrdi3 },
    { "__lshrdi3",      (void *)__lshrdi3 },
#endif
    WHALE_HOST_SYM(JS_WhaleTAU8CountNZ),
    /* Windows stack probe. TCC emits a call to it from any function whose frame
       is a page or larger (x86_64-gen.c: `mov $size,%eax; call __chkstk`), and
       it does not provide the symbol - so a compiled function with a big frame
       failed to link with "undefined symbol '__chkstk'" and fell back to the
       interpreter. WhaleNode carried its own copy in the executable for exactly
       that reason; it belongs here, where the code that needs it is generated. */
#if defined(_WIN32) && (defined(__x86_64__) || defined(__amd64__))
    { "__chkstk",     (void *)whale_jit_chkstk },
    { "___chkstk_ms", (void *)whale_jit_chkstk },
#endif
};
#define WHALE_HOST_SYM_COUNT \
    ((int)(sizeof(whale_host_syms) / sizeof(whale_host_syms[0])))

/* The token stream names identifiers by TinyCC's own ident index, so the ident
   table has to exist before anything can be rendered back to text - the gcc
   backend included. That is not a coupling that can be designed away: the table
   is where the names live. Created once and shared; the symbols registered with
   it are what the TinyCC path resolves generated calls against. */
/* ---------------------------------------------------------------------------
   TinyCC's error sink.

   There used to be none, so `error1()` in libtcc.c fell through to
   `fprintf(stderr, ...)`: a parse error printed a `label 'L18' used but not
   defined` line, and - far worse - every later `tcc_relocate()` re-walked the
   whole state's undefined-symbol list and printed one `error: undefined symbol`
   line per entry. One failed unit therefore produced six figures of output on
   a real project (measured: 94,973 lines on a Vite dev server), burying the
   one line that mattered.

   The sink collects instead: the first message is kept (that is the useful
   one - it names the actual error), the rest are counted, and one line is
   printed per compilation from the failure report. WHALE_JIT_VERBOSE prints
   them all, which is what a debugging session wants. */
static char whale_tcc_first_error[256];
static int whale_tcc_error_count;

static void whale_tcc_error_sink(void *opaque, const char *msg)
{
    (void)opaque;
    if (whale_tcc_error_count == 0)
        snprintf(whale_tcc_first_error, sizeof(whale_tcc_first_error),
                 "%s", msg ? msg : "?");
    /* The comment above promises VERBOSE shows them all; without this the
       report only ever names the first one, which is the one that tells the
       least when a link fails after a parse error (the parse error is the
       cause, the link errors are the poison). */
    if (whale_fail_env("WHALE_JIT_VERBOSE"))
        fprintf(stderr, "[tcc-err] %s\n", msg ? msg : "?");
    whale_tcc_error_count++;
}

static void whale_tcc_error_reset(void)
{
    whale_tcc_first_error[0] = '\0';
    whale_tcc_error_count = 0;
}

/* Rendered on the TinyCC side, which is a separate translation unit: the token
   spellings are TinyCC's, so that is where the renderer lives. */
int JS_WhaleRenderStream(const int *tok, const double *num, int n, char **out);
void JS_WhaleRenderFree(char *p);

/* Defined below, next to the failure accounting that owns it. */
static _Thread_local int whale_jit_speculative;
/* Report what the last compilation's sink collected, once. Called on the
   failure path only, so a successful compile costs nothing. */
static void whale_tcc_error_report(const char *unit)
{
    if (whale_tcc_error_count <= 0)
        return;
    /* A speculative attempt is expected to fail and is withdrawn by
       JS_WhaleJitFailUndo() when the other reading compiles, so printing here
       would report a function that is running native as a fallback. The reason
       is not lost: whale_jit_fail_note() copies it into whale_jit_last_failure. */
    if (!whale_jit_speculative) {
        if (getenv("WHALE_JIT_VERBOSE")) {
            fprintf(stderr, "whale jit: %s: %s%s\n", unit, whale_tcc_first_error,
                    whale_tcc_error_count > 1 ? " (and more)" : "");
        } else {
            fprintf(stderr, "whale jit: %s failed: %s%s\n", unit,
                    whale_tcc_first_error,
                    whale_tcc_error_count > 1 ? " (and more)" : "");
        }
    }
    whale_tcc_error_reset();
}
/* WHALE_JIT_FAILSRC=<dir>: on a failed compile, write the generated C for that
   unit to <dir>/<unit>.c. The parser's complaint names a label or a token
   position; the source is what says which construct produced it. Debug-only
   convenience, and it costs one getenv per failure. */
static void whale_jit_dump_failed_src(const char *unit)
{
    const char *dir = getenv("WHALE_JIT_FAILSRC");
    char path[512];
    char *text = NULL;
    int n;
    FILE *f;

    if (!dir || !*dir)
        return;
    n = JS_WhaleRenderStream(go_tok, go_num, go_len, &text);
    if (n <= 0 || !text)
        return;
    snprintf(path, sizeof(path), "%s/%s.c", dir, unit);
    f = fopen(path, "wb");
    if (f) {
        fwrite(text, 1, (size_t)n, f);
        fclose(f);
        fprintf(stderr, "whale jit: wrote %s\n", path);
    }
    JS_WhaleRenderFree(text);
}

static int whale_jit_state_ensure(void)
{
    TCCState *s;

    if (whale_jit_state)
        return 1;
    s = tcc_new();
    if (!s)
        return 0;
    /* No include path, no library path, no lib path: the token stream is
       already parsed (only the C parser is driven), and the generated code
       names nothing that has to come from a file - every external it calls is
       registered below as a host symbol, and the CRT libraries are skipped.
       Setting tcc_lib_path here would only make TinyCC look for
       libtcc1-*.a on disk if something ever slipped through. */
    tcc_set_output_type(s, TCC_OUTPUT_MEMORY);
    /* Every external the generated code references is registered below as a
       host symbol: the JS_Whale/whale_jit wrappers, the few libc/libm calls,
       and the libgcc-style 64-bit helpers (compiled into this library from
       src/tcc/lib/libtcc1.c). Tell TCC to skip the CRT libraries, so no
       libtcc1 / msvcrt / kernel32 file has to exist anywhere. */
    JS_WhaleTccNoStdLibs(s);
    /* Collect TinyCC's diagnostics instead of letting them go straight to
       stderr - see whale_tcc_error_sink. Installed once, on the state. */
    tcc_set_error_func(s, NULL, whale_tcc_error_sink);
    for (int i = 0; i < WHALE_HOST_SYM_COUNT; i++)
        tcc_add_symbol(s, whale_host_syms[i].name, whale_host_syms[i].addr);
    whale_jit_state = s;
    return 1;
}
/* Compile failures used to be completely silent: `goto fail` returned 0, the
   caller left `whale_jit_entry` NULL, and the function went on being interpreted
   with nothing printed anywhere. That is how a whole optimization round got
   misread - "the case got slower" was really "the unit stopped compiling and we
   were measuring the interpreter".

   The answer is not to print, it is to be askable. A fallback is normal: the
   generator refuses shapes it cannot lower, and a real project refuses dozens of
   them, so a summary line per process is noise in every embedder's stderr - it
   buried the errors that mattered in WhaleNode's test runs. So the count and
   the reason are recorded and readable through JS_WhaleGetLastJitFailure(),
   and nothing is printed unless WHALE_JIT_VERBOSE asks for it. */
static int whale_jit_fail_count;
static char whale_jit_fail_first[3][40];
/* Why the last compile failed, as one line: the unit name plus either the
   opcode the generator gave up on or the parser's first complaint. Empty when
   the last compile succeeded. Read by JS_WhaleGetLastJitFailure(). */
static char whale_jit_last_failure[192];
/* Marks the compiles that are allowed to fail (see whale_jit_fail_note). Set
   by quickjs.c around a speculative attempt; cleared again by the caller. */

void JS_WhaleJitSpeculative(int on)
{
    whale_jit_speculative = on;
}

static void whale_jit_fail_report(void)
{
    if (whale_jit_fail_count <= 0)
        return;
    if (!getenv("WHALE_JIT_VERBOSE"))
        return;
    fprintf(stderr, "whale jit: %d compilation(s) failed and fell back to the "
                    "interpreter: %s%s%s%s\n",
            whale_jit_fail_count, whale_jit_fail_first[0],
            whale_jit_fail_first[1][0] ? ", " : "", whale_jit_fail_first[1],
            whale_jit_fail_first[2][0] ? ", ..." : "");
}

static void whale_jit_fail_note(const char *name)
{
    static int registered;

    /* A *speculative* compile is allowed to fail - that is the whole point of
       trying it. quickjs.c compiles the same function twice under the two
       readings of a closure-slot call (self-recursion, and a captured helper),
       keeps whichever worked, and warns about neither. Counting those here
       reported "3 compilation(s) failed" for fib, a function whose JIT entry
       was installed and running: one real unit and two throwaways. The flag is
       set around the speculative attempt by JS_WhaleJitSpeculative(). */
    if (whale_jit_speculative)
        return;
    if (whale_jit_fail_count < 3)
        snprintf(whale_jit_fail_first[whale_jit_fail_count],
                 sizeof(whale_jit_fail_first[0]), "%s", name);
    whale_jit_fail_count++;
    /* The reason travels with the unit name: the parser's first complaint when
       the tokens did not parse, otherwise the generator's bail line. */
    {
        const char *why = whale_tcc_first_error[0] ? whale_tcc_first_error
                                                   : "generator gave up";
        int n = snprintf(whale_jit_last_failure, sizeof(whale_jit_last_failure),
                         "%s: %s", name, why);

        if (n > 0 && (size_t)n < sizeof(whale_jit_last_failure) && whale_out_line)
            snprintf(whale_jit_last_failure + n, sizeof(whale_jit_last_failure) - (size_t)n,
                     " (line %d)", whale_out_line);
    }
    if (!registered) {
        registered = 1;
        atexit(whale_jit_fail_report);
    }
    /* Nothing is printed here: this note is taken before the caller knows
       whether the other reading of the same function will compile, and
       JS_WhaleJitFailUndo() withdraws it when it does. The summary at exit
       prints only the failures that survived. */
}

/* What the last failed compile refused, as one line; empty when the last
   compile succeeded. This is the askable form of the WHALE_JIT_DUMP output:
   an embedder can check it after loading a script instead of parsing stderr,
   which is the only other way to find out that the JIT is not running. */
int JS_WhaleGetLastJitFailure(char *buf, int len)
{
    int n;

    if (!buf || len <= 0)
        return 0;
    buf[0] = '\0';
    JS_WhaleJitLock();
    if (!whale_jit_last_failure[0]) {
        JS_WhaleJitUnlock();
        return 0;
    }
    n = (int)strlen(whale_jit_last_failure);
    if (n >= len)
        n = len - 1;
    memcpy(buf, whale_jit_last_failure, (size_t)n);
    buf[n] = '\0';
    JS_WhaleJitUnlock();
    return n;
}

/* How many compiles have failed so far in this process. */
int JS_WhaleJitFailureCount(void)
{
    int n;

    JS_WhaleJitLock();
    n = whale_jit_fail_count;
    JS_WhaleJitUnlock();
    return n;
}

/* Withdraw the most recent failure.

   The first reading of a closure-slot call is a guess: self-recursion is tried
   first, and when it does not compile the same function is compiled again with
   the other reading. A caller of a captured helper has no useful self reading,
   so the first attempt failing is the expected outcome of the guess, not a
   fallback - by the time the summary is printed the function has a JIT entry
   and is running native. Without this the report claimed a fallback for
   exactly the functions that compiled.

   Keyed by position rather than by name: the name here is the compile unit
   (`whale_jit_core_N`), which the caller that knows the later attempt succeeded
   does not have. Compiles are serialized by the lock; a speculative attempt and
   this undo are on the same thread. */
void JS_WhaleJitFailUndo(void)
{
    JS_WhaleJitLock();
    if (whale_jit_fail_count > 0) {
        whale_jit_fail_count--;
        if (whale_jit_fail_count < 3)
            whale_jit_fail_first[whale_jit_fail_count][0] = '\0';
    }
    JS_WhaleJitUnlock();
}

static int whale_tcc_compile(JSContext *ctx, const char *src, void **entry_out, void **handle_out)
{
    TCCState *s;
    void *fn;

    /* Never resume a finished token stream on the next compilation. */
    whale_tok_active = 0;

    /* One TCCState for the whole process. tcc_new() rebuilds global compiler
       state (it releases sym_pools, which every state shares) and there is
       nothing to gain from paying for that per compile: the state is created
       once, every later compile is just another file inside it, and it lives
       until process exit. The generated names carry a counter because the code
       accumulates in this one state. */
    if (!whale_jit_state_ensure())
        return 0;
    s = whale_jit_state;

    /* fresh names per compile: the code accumulates in this one state */
    /* One JS function becomes two C functions (a core and a wrapper). Pinned
       registers have to span both, so claim the map for the whole compilation
       rather than letting each C function reset it. */
    JS_WhalePinEnter();
    snprintf(whale_core_name, sizeof(whale_core_name), "whale_jit_core_%u", ++whale_jit_seq);
    snprintf(whale_entry_name, sizeof(whale_entry_name), "whale_jit_fn_%u", whale_jit_seq);
    snprintf(whale_nat_name, sizeof(whale_nat_name), "whale_jit_nat_%u", whale_jit_seq);

    /* Drive TinyCC's parser with the tokens the generator pushed: no source
       text is parsed and no header is read. */
    (void)src;
    whale_tcc_error_reset();
    if (!JS_WhaleCompileTokens(s, whale_gen_cb, NULL)) {
        /* Which side of the hand-off failed matters: the generator bailing on an
           opcode is a different problem from the tokens not parsing or TinyCC
           failing later. All of them end up here. */
        if (getenv("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale jit: compile failed (gen_ok=%d at line %d)\n",
                    whale_gen_ok, whale_out_line);
        whale_tcc_error_report(whale_core_name);
        /* Only a unit the generator finished is worth dumping: when it bailed
           (gen_ok 0) the stream is truncated, so the rendered source is just
           the prologue and says nothing about the failure. */
        if (whale_gen_ok)
            whale_jit_dump_failed_src(whale_core_name);
        goto fail;
    }
    /* Diagnostics: write the object out so the machine code TinyCC actually
       produced can be disassembled (objdump -d). Everything so far has been read
       from the generated C, which is one step removed from what runs.
       (Diagnostic: debug builds only.) */
#ifdef WHALE_DEBUG
    if (getenv("WHALE_JIT_OBJ")) {
        char objbuf[256];
        FILE *df;

        /* fresh names per compile, so the sequence number identifies the unit */
        snprintf(objbuf, sizeof(objbuf), "%s/whale_%u.bin", getenv("WHALE_JIT_OBJ"), whale_jit_seq);
        df = fopen(objbuf, "wb");
        if (df) {
            JS_WhaleDumpCode(df);
            fclose(df);
            fprintf(stderr, "whale jit: wrote %s\n", objbuf);
        }
    }
#endif
    whale_tcc_error_reset();
    if (tcc_relocate(s, TCC_RELOCATE_AUTO) < 0) {
        whale_tcc_error_report(whale_core_name);
        /* Only a unit the generator finished is worth dumping: when it bailed
           (gen_ok 0) the stream is truncated, so the rendered source is just
           the prologue and says nothing about the failure. */
        if (whale_gen_ok)
            whale_jit_dump_failed_src(whale_core_name);
        goto fail;
    }
    fn = tcc_get_symbol(s, whale_entry_name);
    if (!fn) {
        if (getenv("WHALE_JIT_VERBOSE"))
            fprintf(stderr, "whale jit: %s: symbol not found after relocate\n",
                    whale_entry_name);
        goto fail;
    }

    if (getenv("WHALE_JIT_DUMP"))
        fprintf(stderr, "whale jit: %s -> %p\n", whale_entry_name, fn);
    if (getenv("WHALE_JIT_SRC_DUMP")) {
        char *text = NULL;
        int n = JS_WhaleRenderStream(go_tok, go_num, go_len, &text);

        if (n > 0 && text) {
            char path[512];
            FILE *df;

            snprintf(path, sizeof(path), "%s/%s.c", getenv("WHALE_JIT_SRC_DUMP"),
                     whale_entry_name);
            df = fopen(path, "wb");
            if (df) {
                fwrite(text, 1, (size_t)n, df);
                fclose(df);
            }
            JS_WhaleRenderFree(text);
        }
    }


    *entry_out = fn;
    *handle_out = s;
    JS_WhalePinLeave();
    return 1;
  fail:
    /* keep the state: it owns every previously compiled function's code, and
       tcc_delete() would release the global symbol pools they share */
    whale_jit_fail_note(whale_core_name);
    JS_WhalePinLeave();
    return 0;
}

/* ---- the gcc backend ------------------------------------------------------
   A second consumer of the same token stream. TinyCC parses those tokens inside
   this process; a gcc driver only reads text, so the stream is rendered with
   JS_WhaleRenderStream - the function the WHALE_JIT_SRC dump already uses - and
   handed to the driver's stdin pipe, which keeps the source in memory. What
   comes back is a shared object, and the loader loads that from a file, so it
   is written under %TEMP% for exactly as long as it takes to map, then removed.

   The host functions the generated code calls are resolved at link time, so the
   executable has to export them (whale_host_syms) and dlltool has to turn that
   export table into an import library. The library does not depend on the
   function being compiled, so it is built once and cached.
   ------------------------------------------------------------------------ */
/* Rendered on the TinyCC side, which is a separate translation unit: the token
   spellings are TinyCC's, so that is where the renderer lives. */
int JS_WhaleRenderStream(const int *tok, const double *num, int n, char **out);
void JS_WhaleRenderFree(char *p);
#define WHALE_CC_PATH 640

/* The backend driver the embedder chose with JS_WhaleSetJitCc, and its flags.
   Process-global on purpose: the JIT backend (and the TinyCC state beneath it)
   is process-global, so a per-context setting could not have two backends live
   at once anyway. Empty means "not chosen" - the TinyCC backend stays. */
static char whale_cc_driver[WHALE_CC_PATH];
static char whale_cc_flags[WHALE_CC_PATH];

void JS_WhaleSetJitCc(const char *driver, const char *flags)
{
    JS_WhaleJitLock();
    if (driver && *driver)
        snprintf(whale_cc_driver, sizeof(whale_cc_driver), "%s", driver);
    else
        whale_cc_driver[0] = '\0';
    if (flags && *flags)
        snprintf(whale_cc_flags, sizeof(whale_cc_flags), "%s", flags);
    else
        whale_cc_flags[0] = '\0';
    JS_WhaleJitUnlock();
}

static int whale_gcc_compile(JSContext *ctx, const char *src, void **entry_out, void **handle_out)
{
    const char *cc = whale_cc_driver;
#ifdef _WIN32
    const char *tmp = getenv("TEMP");
#else
    /* POSIX: TEMP is a Windows convention; TMPDIR is the equivalent, with
       /tmp as the fallback every Unix has. */
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = "/tmp";
#endif
    const char *extra;
    char *text = NULL;
    char obj[WHALE_CC_PATH], cmd[WHALE_CC_PATH * 4];
    TCCState *s;
    FILE *pipe;
    void *fn;
    int n, ok = 0;

    (void)src;
    if (!cc || !*cc)
        return 0;
#ifndef _WIN32
    if (!tmp || !*tmp)
        return 0;
#endif
    /* The state and its host symbols: the object below references them, and
       pe_build_imports binds its undefined symbols to these addresses - the
       same mechanism the TinyCC path uses. No import library, no exports. */
    if (!whale_jit_state_ensure())
        return 0;
    s = whale_jit_state;

    snprintf(whale_core_name, sizeof(whale_core_name), "whale_jit_core_%u", ++whale_jit_seq);
    snprintf(whale_entry_name, sizeof(whale_entry_name), "whale_jit_fn_%u", whale_jit_seq);
    snprintf(whale_nat_name, sizeof(whale_nat_name), "whale_jit_nat_%u", whale_jit_seq);

    /* The generator alone: TinyCC's parser is not driven, because the consumer
       on this path reads text. The tokens are already in final order in
       go_tok/go_num when it returns. */
    if (!whale_jit_gen(ctx, whale_gen_info, NULL))
        return 0;
    n = JS_WhaleRenderStream(go_tok, go_num, go_len, &text);
    if (!text)
        return 0;
    if (n <= 0)
        goto done;

    /* gcc only compiles (`-c`): the object is linked by this process's own
       TinyCC state (pe_load_coff), never by an external linker, and there is
       no shared object, no export table, no LoadLibrary. The assembler cannot
       write to stdout, so the object takes a temporary file; the source still
       travels by pipe and is never written out.
       -fno-strict-aliasing is not optional: the generated code reaches through
       casts the compiler cannot see the provenance of, and -O2 is entitled to
       assume otherwise. TinyCC does not care, so this only shows up here.
       The flag override comes from JS_WhaleSetJitCc's second argument. */
    snprintf(obj, sizeof(obj), "%s/whale_jit_%u.o", tmp, whale_jit_seq);
    remove(obj);
    extra = whale_cc_flags[0] ? whale_cc_flags : NULL;
    if (!extra)
        extra = "";
#ifdef _WIN32
    /* The outer quotes are for cmd.exe, which otherwise strips the driver's own
       quotes - same reason as the dlltool call used to need. */
    snprintf(cmd, sizeof(cmd),
             "\"\"%s\" -x c - -c -w -fno-strict-aliasing "
             "-Wno-error=incompatible-pointer-types %s -o \"%s\"\"",
             cc, *extra ? extra : "-O2", obj);
#else
    /* sh: the quotes around the driver are the shell's, and the source still
       arrives on stdin. */
    snprintf(cmd, sizeof(cmd),
             "\"%s\" -x c - -c -w -fno-strict-aliasing "
             "-Wno-error=incompatible-pointer-types %s -o \"%s\"",
             cc, *extra ? extra : "-O2", obj);
#endif
    if (whale_dbg_env("WHALE_JIT_DUMP"))
        fprintf(stderr, "whale gcc: %s\n", cmd);
#ifdef _WIN32
    pipe = _popen(cmd, "w");
#else
    pipe = popen(cmd, "w");
#endif
    if (!pipe) {
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale gcc: cannot start the driver\n");
        goto done;
    }
    fwrite(text, 1, n, pipe);
#ifdef _WIN32
    if (_pclose(pipe) != 0) {
#else
    if (pclose(pipe) != 0) {
#endif
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale gcc: driver failed\n");
        goto done;
    }
    if (tcc_add_file(s, obj) < 0) {
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale gcc: tcc cannot load %s\n", obj);
        goto done_unlink;
    }
    /* tcc_add_file does not go through JS_WhaleCompileTokens, whose epilogue
       clears runtime_main: without the same clearing the next pe_output_file
       treats the state as "run a program" and injects an unresolvable
       __runmain plus the CRT libraries. */
    JS_WhaleTccClearRuntimeMain(s);
    if (tcc_relocate(s, TCC_RELOCATE_AUTO) < 0) {
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale gcc: relocate failed\n");
        goto done_unlink;
    }
    fn = tcc_get_symbol(s, whale_entry_name);
    if (!fn) {
        if (whale_dbg_env("WHALE_JIT_DUMP"))
            fprintf(stderr, "whale gcc: %s not found\n", whale_entry_name);
        goto done_unlink;
    }
    if (whale_dbg_env("WHALE_JIT_DUMP"))
        fprintf(stderr, "whale gcc: %s -> %p\n", whale_entry_name, fn);
    *entry_out = fn;
    /* the single TCCState is process-wide and must outlive the functions it
       hosts, same as the TinyCC path: no per-function handle to release */
    *handle_out = (void *)s;
    /* WHALE_JIT_KEEP holds the object back for a post-mortem: objdump -d on
       it is the only account of what gcc actually emitted. */
    if (whale_dbg_env("WHALE_JIT_KEEP")) {
        fprintf(stderr, "whale gcc: kept %s\n", obj);
    } else {
        remove(obj);
    }
    ok = 1;
  done:
    JS_WhaleRenderFree(text);
    return ok;
  done_unlink:
    remove(obj);
    goto done;
}

static void whale_gcc_release(void *handle)
{
    /* same as the TinyCC path: the state outlives every function in it */
    (void)handle;
}

static JSWhaleJitBackend whale_backend_gcc = {
    "gcc",
    whale_gcc_compile,
    whale_gcc_release,
};
static void whale_tcc_release(void *handle)
{
    /* the single TCCState is process-wide and must outlive the functions it
       hosts, so dropping one function's handle must not tear it down */
    (void)handle;
}

static JSWhaleJitBackend whale_backend_tcc = {
    "tcc",
    whale_tcc_compile,
    whale_tcc_release,
};

/* The active backend. Swapping this pointer is the AOT insertion point. */
static JSWhaleJitBackend *whale_jit_backend = &whale_backend_tcc;

/* Public entry: compile one function's bytecode and hand back the entry point. */
static _Thread_local void *whale_last_nat_entry;

void *JS_WhaleJitLastNatEntry(void)
{
    return whale_last_nat_entry;
}

int JS_WhaleJitCompileFunction(JSContext *ctx, const JSWhaleFuncInfo *info,
                               void **entry_out, void **handle_out)
{
    void *entry = NULL, *handle = NULL;
    int ok = 0;

    if (!entry_out || !handle_out || !info || info->native_only)
        return 0;
    if (!JS_WhaleJitCompileEnter())
        return 0;
    whale_last_nat_entry = NULL;
    whale_gen_ctx = ctx;
    whale_gen_info = info;

    if (whale_dbg_env("WHALE_JIT_DUMP")) {
        /* there is no source text any more: the generator emits tokens straight
           into TinyCC. The probe only shows that we really are inside the
           TinyCC translation unit. */
        fprintf(stderr, "whale tcc internal probe: vstack cap=%d\n", JS_WhaleTccProbe());
    }

    /* gcc is opt-in twice over: the embedder names a driver with
       JS_WhaleSetJitCc, and marks the function with JS_WhaleSetJitCcForFunction.
       Everything else stays on TinyCC - no toolchain needed, no behaviour
       change - which is why this is per function and not a global switch.
       (The old import-library sentence is gone with the .dll path: the object
       is linked in-process, so there is nothing to build on first use.) */
    if (info->prefer_gcc && whale_cc_driver[0])
        whale_jit_backend = &whale_backend_gcc;
    else
        whale_jit_backend = &whale_backend_tcc;
    if (!whale_jit_backend->compile(ctx, NULL, &entry, &handle))
        goto done;

    /* Both backends compile into the one process-wide TCCState, so the numeric
       leaf (if the generator emitted one) is resolvable from here. */
    if (whale_gen_nat && whale_jit_state)
        whale_last_nat_entry = tcc_get_symbol(whale_jit_state, whale_nat_name);

    *entry_out = entry;
    *handle_out = handle;
    ok = 1;
done:
    JS_WhaleJitCompileLeave();
    return ok;
}

void JS_WhaleJitRelease(void *handle)
{
    if (handle) {
        JS_WhaleJitLock();
        whale_jit_backend->release(handle);
        JS_WhaleJitUnlock();
    }
}

/* ---- compile-through-the-engine entry for extensions --------------------
 * A second consumer of the token stream, next to the JS JIT: an extension that
 * translates something else into C (the WebAssembly extension does this) gets
 * the same parser and the same one TCCState the JIT uses.
 *
 * The state has to be this one. It is a process-wide singleton (tcc_new()
 * returns the existing state), because a second state would reset the symbol
 * pools every state shares and invalidate everything already compiled. So the
 * extension never creates a state of its own; it hands its tokens here.
 *
 * The caller supplies the body: `emit` is called with the parser ready, and is
 * expected to push a complete C function through JS_WhaleTok*. Returns 1 on
 * success and stores the entry symbol's address in *fn_out. */
int JS_WhaleCompileExtern(void (*emit)(void *), void *emit_ctx,
                          const char *symbol, void **fn_out)
{
    TCCState *s;
    void *fn;
    int ok = 0;

    if (!emit || !symbol || !fn_out)
        return 0;
    *fn_out = NULL;
    if (!JS_WhaleJitCompileEnter())
        return 0;
    if (!whale_jit_state_ensure())
        goto done;
    s = whale_jit_state;

    /* Fresh names are not needed: the caller picked a unique symbol, and the
       code accumulates in the one state.
       When the parser rejects the stream it has already unwound the unit (see
       JS_WhaleCompileTokens' error path), so returning here leaves the state as
       it was - the next compile starts clean. That is what makes a partial
       translation possible: one function the translator mishandles costs that
       function, not the ones after it. */
    if (!JS_WhaleCompileTokens(s, emit, emit_ctx))
        goto done;
    /* Compile only: the caller relocates once for the whole batch
       (JS_WhaleRelocateExtern) and takes addresses afterwards. Relocating here
       would move every function compiled before this one. */
    fn = tcc_get_symbol(s, symbol);
    *fn_out = fn;
    ok = 1;
done:
    JS_WhaleJitCompileLeave();
    return ok;
}

/* Relocate the shared state once and resolve every symbol a batch added.
 *
 * This exists because relocating moves everything: a function pointer taken
 * from the state before a later relocate points at memory the relocate has
 * since rewritten, and calling it crashes. So a batch of JS_WhaleCompileExtern
 * calls is followed by exactly one of these, and the addresses are taken
 * afterwards. */
int JS_WhaleRelocateExtern(void)
{
    int ok = 0;

    if (!JS_WhaleJitCompileEnter())
        return 0;
    if (!whale_jit_state_ensure())
        goto done;
    /* Same reason as in JS_WhaleCompileTokens: pe_output_file() records an
       entry symbol in runtime_main, and a later relocate would then inject an
       unresolvable __runmain plus the CRT libraries. This code is never a
       program. (The field is private to TinyCC, hence the wrapper.) */
    JS_WhaleTccClearRuntimeMain(whale_jit_state);
    if (tcc_relocate(whale_jit_state, TCC_RELOCATE_AUTO) < 0)
        goto done;
    /* tcc_relocate() bumped the generation itself, so every address handed out
       before this point is now marked stale - including ones taken by the JS
       JIT, which shares the state. */
    ok = 1;
done:
    JS_WhaleJitCompileLeave();
    return ok;
}

/* Bumped by every tcc_relocate(). An address obtained from JS_WhaleFindSymbol
   is only valid for the generation it was taken in: relocate moves the code
   inside the one shared TCCState. A consumer that caches addresses records the
   generation alongside them and re-resolves when it no longer matches. This
   replaces the previous "keep a process-global list of every live instance and
   rebind them all" approach, which crashed when a JSRuntime was destroyed - the
   list kept pointers into memory the runtime had already freed.
 *
 * The counter lives in TinyCC rather than here because the JS JIT compiles into
 * the same state: a relocate it performs would otherwise leave a wasm instance
 * holding stale entries with nothing to notice it. */
unsigned JS_WhaleJitGeneration(void)
{
    unsigned gen;

    JS_WhaleJitLock();
    gen = tcc_reloc_generation;
    JS_WhaleJitUnlock();
    return gen;
}

/* A symbol's address in the relocated state, or NULL. */
void *JS_WhaleFindSymbol(const char *symbol)
{
    void *fn;

    if (!symbol)
        return NULL;
    JS_WhaleJitLock();
    fn = whale_jit_state ? tcc_get_symbol(whale_jit_state, symbol) : NULL;
    JS_WhaleJitUnlock();
    return fn;
}

/* The environment the generated code resolves against: the engine registers
   every external the JIT's own code may call as a host symbol, and translated
   wasm needs the same few libc helpers (memcpy/memset/fmod, the double<->int
   conversions). Extensions call this once before compiling. Returns 1 when the
   state exists. */
int JS_WhaleJitReady(void)
{
    int ok;

    JS_WhaleJitLock();
    ok = whale_jit_state_ensure();
    JS_WhaleJitUnlock();
    return ok;
}

/* Register one host symbol for code compiled through JS_WhaleCompileExtern.
 * An extension's translated code calls its own runtime helpers, and those have
 * to be resolvable in the engine's state. The name is copied, because
 * tcc_add_symbol keeps the pointer it is given.
 *
 * A symbol is not a declaration: the generated token stream still has to
 * declare what it calls, or TinyCC assumes `int fn()` and objects to the return
 * type. Both halves are the caller's job. */
int JS_WhaleAddHostSymbol(const char *name, void *addr)
{
    char *copy;
    size_t len;
    int ok = 0;

    if (!name || !*name || !addr)
        return 0;
    JS_WhaleJitLock();
    if (!whale_jit_state_ensure())
        goto done;
    len = strlen(name);
    copy = malloc(len + 1);
    if (!copy)
        goto done;
    memcpy(copy, name, len + 1);
    tcc_add_symbol(whale_jit_state, copy, addr);
    ok = 1;
done:
    JS_WhaleJitUnlock();
    return ok;
}

#if defined(WHALE_AOT_ENABLED) && !defined(WHALE_AOT_RUNTIME_ONLY)
/* Offline artifacts may move between processes and CPUs. Never embed
   process-local atom numbers, shapes, dispatch ids or closure references.
   The small allowlist also excludes calls and any observable side effect. */
static int whale_numeric_leaf(const JSWhaleFuncInfo *info)
{
    if (!info->is_normal || info->closure_var_count || info->var_ref_count ||
        info->arg_count > 8 || info->byte_code_len > 4096)
        return 0;
    for (int i = 0; i < info->byte_code_len;) {
        int op = info->byte_code[i], size = whale_op_size_of(op);
        if (size <= 0 || size > info->byte_code_len - i)
            return 0;
        switch (op) {
        case OP_get_arg: case OP_get_arg0: case OP_get_arg1:
        case OP_get_arg2: case OP_get_arg3:
        case OP_push_minus1: case OP_push_0: case OP_push_1: case OP_push_2:
        case OP_push_3: case OP_push_4: case OP_push_5: case OP_push_6:
        case OP_push_7: case OP_push_i8: case OP_push_i16: case OP_push_i32:
        case OP_neg: case OP_mul: case OP_div: case OP_add: case OP_sub:
            break;
        case OP_return:
            return i + size == info->byte_code_len;
        default:
            return 0;
        }
        i += size;
    }
    return 0;
}

#include "whale_numeric.inc"

int JS_WhaleRenderNumeric(JSContext *ctx, const JSWhaleFuncInfo *info,
                          unsigned index, char **source, int *guard_pc)
{
    JSWhaleFuncInfo local = *info;
    int start, n, result = 0;
    char *text = NULL;
    *source = NULL;
    *guard_pc = -1;
    if (info->native_only)
        return 0;
    if (!whale_numeric_leaf(info))
        return whale_numeric_render(ctx, info, index, source, guard_pc);
    if (!JS_WhaleJitCompileEnter())
        return 0;
    if (!whale_jit_state_ensure())
        goto done;
    local.prefer_gcc = 1; /* retain the C core on direct-emitter hosts */
    snprintf(whale_core_name, sizeof(whale_core_name), "whale_core_%u", index);
    if (!whale_jit_gen(ctx, &local, &start))
        goto done;
    n = JS_WhaleRenderStream(go_tok + start, go_num + start, go_len - start, &text);
    if (text && n > 0) {
        *source = js_malloc(ctx, (size_t)n + 1);
        if (*source) {
            memcpy(*source, text, n);
            (*source)[n] = 0;
            result = 1;
        } else {
            result = -1;
        }
    }
    JS_WhaleRenderFree(text);
done:
    JS_WhaleJitCompileLeave();
    return result;
}

#endif
#else /* !WHALE_JIT_AVAILABLE ------------------------------------------------ */

#if defined(WHALE_AOT_ENABLED) && !defined(WHALE_AOT_RUNTIME_ONLY)
int JS_WhaleRenderNumeric(JSContext *ctx, const JSWhaleFuncInfo *info,
                          unsigned index, char **source, int *guard_pc)
{
    (void)ctx; (void)info; (void)index;
    *source = NULL;
    *guard_pc = -1;
    return 0;
}

#endif
/* Interpreter-only builds keep the same API. Even unoptimised builds must
   link the per-compilation results referenced by the interpreter. */
_Thread_local int whale_gen_pure;
_Thread_local int whale_gen_objs;
_Thread_local int whale_gen_self_ref;
_Thread_local int whale_assume_self;

void JS_WhaleJitSpeculative(int on) { (void)on; }
void JS_WhaleJitFailUndo(void) {}
int JS_WhaleJitFailureCount(void) { return 0; }
unsigned JS_WhaleJitGeneration(void) { return 0; }

int JS_WhaleGetLastJitFailure(char *buf, int len)
{
    if (buf && len > 0)
        *buf = '\0';
    return 0;
}

int JS_WhaleJitCompileFunction(JSContext *ctx, const JSWhaleFuncInfo *info,
                               void **entry_out, void **handle_out)
{
    (void)ctx;
    (void)info;
    if (entry_out)
        *entry_out = NULL;
    if (handle_out)
        *handle_out = NULL;
    return 0;
}

void JS_WhaleJitRelease(void *handle)
{
    (void)handle;
}

void *JS_WhaleJitLastNatEntry(void)
{
    return NULL;
}

void JS_WhaleSetJitCc(const char *driver, const char *flags)
{
    (void)driver;
    (void)flags;
}

/* Extension compilation goes through the same TinyCC state, so with no JIT
 * there is nothing to compile into. The WebAssembly extension then keeps its
 * interpreted wasm3 path, which is a supported mode on every target. */
int JS_WhaleCompileExtern(void (*emit)(void *), void *emit_ctx,
                          const char *symbol, void **fn_out)
{
    (void)emit;
    (void)emit_ctx;
    (void)symbol;
    if (fn_out)
        *fn_out = NULL;
    return 0;
}

int JS_WhaleRelocateExtern(void)
{
    return 0;
}

void *JS_WhaleFindSymbol(const char *symbol)
{
    (void)symbol;
    return NULL;
}

int JS_WhaleJitReady(void)
{
    return 0;
}

int JS_WhaleAddHostSymbol(const char *name, void *addr)
{
    (void)name;
    (void)addr;
    return 0;
}

#endif /* WHALE_JIT_AVAILABLE */
