/*
 * WhaleJS: wwx64 - x86-64 direct machine-code emitter for the numeric core
 * (Windows x64 ABI). This is codegen_wwx64; it replaces the whale_emit_x64.c
 * skeleton (route B, notes <67>/<87>/<94>/<100>).
 *
 * What it replaces: the C-token detour for the numeric core. TinyCC spills
 * every named C variable at every statement boundary and has no register
 * allocator (notes/reg-alloc-plan.md: five pinned-register rounds, 5-12%
 * ceiling). The whale_jit.c generator fuses expressions to work around that;
 * the fused program is exactly what this emitter lowers. The same bytecode is
 * walked once to build a statement cache (the "AST" the project brief asks
 * for), def/use positions come from that cache (no separate IR - notes <99>:
 * the IR translator was deleted and stays deleted), an extended linear scan
 * assigns registers over those positions, and machine code is emitted
 * straight from the statements. The statement cache lives for one compile and
 * is freed before the emitter returns.
 *
 * Contract with the TinyCC backend (compatibility):
 *   - the emitter produces ONLY the numeric core
 *       double core(void *ctx, JSValue *args, double *An, int *deopt,
 *                   JSValue *ret_obj, void *var_refs)
 *     in the Windows x64 calling convention, as machine code. The engine
 *     entry, the nat entry and every wrapper keep going through TinyCC: the
 *     wrapper calls the core by its whale_jit_core_<n> symbol, which
 *     whale_jit.c registers with tcc_add_symbol() before the token compile.
 *   - *deopt = 1 + return 0 on anything the double domain cannot express;
 *     the caller drops the result and re-interprets the frame (the protocol
 *     the C core uses; *deopt = 2 never happens here - the core makes no
 *     call that can raise).
 *   - the bytecode walk accepts exactly the numeric-leaf subset (the opcode
 *     switch below); anything else bails with 0 and the caller falls back to
 *     the generator + TinyCC path. Correctness never depends on coverage.
 *
 * Register model (Windows x64: xmm6-15 and rbx/rbp/rdi/rsi/r12-r15 are
 * callee-saved; rax/rcx/rdx/r8-r11 and xmm0-5 are volatile):
 *   xmm0-xmm5   volatile: double-domain expression temporaries
 *   xmm6-xmm13  callee-saved: the ELS pool. A local placed in one of these
 *               survives helper calls and self-recursion with no save/restore
 *               and no write-back - loop-carried locals ride in xmm across
 *               the whole loop, which is the whole point of this file.
 *   rax         reserved: ToInt32 / int-division results
 *   rcx/rdx/r8-r11 volatile: int-domain expression temporaries
 *   r12         callee-saved: the cvttsd2si overflow canary (INT64_MIN)
 *   r13         callee-saved: the An (unboxed args) pointer
 *
 * Extended linear scan, in the shape this emitter uses:
 *   - one range per definition of a local, spanning [def, last use before the
 *     next definition in linear order];
 *   - a use whose reaching-definition set has more than one site (loop heads,
 *     loop exits, if/else joins) unions the ranges of all its reaching
 *     definitions into one group with a shared register - that is the phi
 *     resolution, and it is what lets the register hold the variable across
 *     the back edge with no store/reload per iteration;
 *   - groups are allocated whole: a group lives in one register for its whole
 *     extent or is memory-resident. No mid-interval splitting: eviction picks
 *     the active group with the furthest end (the classic linear-scan spill
 *     choice) and that group degrades to its frame slot for the rest of the
 *     function, which is always correct.
 *   - a definition inside a group writes the register; a group without a
 *     register reads and writes its frame slot (which the prologue
 *     NaN-initialises, so a never-assigned local reads NaN - what QuickJS's
 *     own frame initialisation would have produced, and strictly safer than
 *     the C core's uninitialised stack slot).
 *
 * ISA pluggability (notes/backend-isa-extensions.md): the baseline is SSE2
 * scalar, chosen from a capability table filled by CPUID once per process.
 * The AVX layer selects VEX three-operand encodings when the OS and CPU both
 * support them; the SSE4.2 layer adds roundsd. WHALE_WWX64_ISA overrides the
 * bits for testing. Packed SIMD needs vectorizable loops, which the numeric
 * core does not produce yet - the selection layer is wired and exercised
 * (WHALE_WWX64_ISA=avx2 runs the VEX path through the full suite); packed
 * forms land when the frontend hands over shapes that can use them.
 *
 * Env knobs:
 *   WHALE_WWX64=0        disable the emitter entirely (A/B switch)
 *   WHALE_WWX64_ISA=...  force isa bits: sse42,avx,avx2 (comma list)
 *   WHALE_WWX64_DUMP=dir write each core to dir/wwx64_<n>.bin for objdump
 *   WHALE_WWX64_STATS=1  one stderr line per compile: sizes, groups, spills
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "quickjs.h"
#include "whale_dbg.h"
#include "whale_jit.h"
#include "whalejs.h"

#ifdef WHALE_JIT_AVAILABLE

/* ---- opcode ids, numbered exactly like the engine: the permanent DEF
   entries first, then the temporary def() entries at OP_TEMP_START (the
   engine strips those from final bytecode, but the numbering must line up
   or every later DEF value is wrong) ---- */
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
} WOpEnum;

int JS_WhaleToInt32(double d);          /* quickjs.c: the spec ToInt32 */
extern _Thread_local int whale_assume_self;           /* tcc iface: this reading is the
                                           self-recursive one */
JSValue *JS_WhaleVarRefPval(JSContext *ctx, void *var_refs, int idx);

static int wwx64_dbg_env(const char *name)
{
    const char *s = getenv(name);

    return s && *s && *s != '0';
}

/* ======================================================================
 * 0. calling convention
 * ====================================================================
 * The core is called by the TinyCC-compiled wrapper, built by the same
 * compiler as this file - the ABI is a compile-time fact. Shared: the
 * signature is six integer slots (SysV keeps ALL of them in registers),
 * the double result returns in xmm0, and rsp is 16-aligned at each call.
 * Divergences that matter to the register model:
 *   - Windows: xmm6-15 callee-saved -> the ELS pool (xmm6-13) survives
 *     every call untouched. SysV: all xmm caller-saved -> the pool is
 *     saved/restored in the prologue/epilogue (self-recursion stays free:
 *     the callee restores the caller's pool) and around the two mid-body
 *     cold calls (fmod, ToInt32) via ww_pool_save/restore.
 *   - Windows owns a 32-byte shadow space per call; SysV has none.
 *   - commit path: VirtualAlloc vs mmap (both RWX, both process-lifetime). */

#ifdef _WIN32
#define WWABI_WIN 1
#else
#define WWABI_WIN 0
#endif

#if WWABI_WIN
#define WW_PREG_CTX     X_RCX
#define WW_PREG_ARGS    X_RDX
#define WW_PREG_AN      X_R8
#define WW_PREG_DEOPT   X_R9
#define WW_PREG_VREFS   X_R9
#else
#define WW_PREG_CTX     X_RDI
#define WW_PREG_ARGS    X_RSI
#define WW_PREG_AN      X_RDX
#define WW_PREG_DEOPT   X_RCX
#define WW_PREG_VREFS   X_R9
#endif

/* ======================================================================
 * 1. capability detection (CPUID once per process)
 * ==================================================================== */

typedef struct {
    int sse2;      /* baseline: always 1 on x86-64 */
    int sse4_2;
    int avx;       /* AVX OS+CPU support (xgetbv checked) */
    int avx2;
} WWIsa;

static WWIsa wwx64_isa;
static int wwx64_isa_ready;

#ifdef _MSC_VER
#include <intrin.h>
static void wwx64_cpuid(int leaf, int sub, int abcd[4])
{
    __cpuidex(abcd, leaf, sub);
}
static uint64_t wwx64_xgetbv(int ctr)
{
    return _xgetbv(ctr);
}
#else
static void wwx64_cpuid(int leaf, int sub, int abcd[4])
{
    int a = leaf, c = sub;

    __asm__ volatile("cpuid"
                     : "=a"(abcd[0]), "=b"(abcd[1]), "=c"(abcd[2]), "=d"(abcd[3])
                     : "0"(a), "2"(c));
}
static uint64_t wwx64_xgetbv(int ctr)
{
    uint32_t lo, hi;

    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(ctr));
    return ((uint64_t)hi << 32) | lo;
}
#endif

static void wwx64_isa_detect(void)
{
    int abcd[4];
    const char *force;

    memset(&wwx64_isa, 0, sizeof(wwx64_isa));
    wwx64_isa.sse2 = 1;

    wwx64_cpuid(1, 0, abcd);
    wwx64_isa.sse4_2 = (abcd[2] >> 20) & 1;
    if ((abcd[2] >> 27) & 1) {              /* OSXSAVE: xgetbv is legal */
        uint64_t xcr0 = wwx64_xgetbv(0);

        if ((xcr0 & 6) == 6) {              /* XMM and YMM state enabled */
            wwx64_isa.avx = (abcd[2] >> 28) & 1;
            wwx64_cpuid(7, 0, abcd);
            if (wwx64_isa.avx)
                wwx64_isa.avx2 = (abcd[1] >> 5) & 1;
        }
    }

    force = getenv("WHALE_WWX64_ISA");
    if (force && *force) {
        char buf[64];
        char *p, *tok;

        snprintf(buf, sizeof(buf), "%s", force);
        wwx64_isa.sse4_2 = wwx64_isa.avx = wwx64_isa.avx2 = 0;
        for (p = buf; (tok = strtok(p, ",")) != NULL; p = NULL) {
            if (!strcmp(tok, "sse42") || !strcmp(tok, "sse4_2"))
                wwx64_isa.sse4_2 = 1;
            else if (!strcmp(tok, "avx"))
                wwx64_isa.avx = 1;
            else if (!strcmp(tok, "avx2")) {
                wwx64_isa.avx = 1;          /* AVX2 encodings imply AVX */
                wwx64_isa.avx2 = 1;
            }
        }
    }
    wwx64_isa_ready = 1;
}

/* ======================================================================
 * 2. code buffer: byte emitters, literal pool, fixups
 * ==================================================================== */

typedef struct {
    uint8_t *buf;
    size_t len, cap;
} WWB;

/* rip-relative displacements are unknown while the pool sits behind the code;
   every such site records where its disp32 lives and what it points at, and
   is fixed once the pool's offset is known. */
typedef struct {
    size_t site;        /* buf offset of the disp32 field */
    int kind;           /* 0 = ptr table slot, 1 = double pool, 2 = i32 pool,
                           3 = the 16-byte vector, 4 = i64 canary pair */
    int idx;
} WWRipFix;

typedef struct {
    size_t site;        /* buf offset of the rel32 field */
    int stmt;           /* target statement; -1 = this core's own entry */
} WWBrFix;

typedef struct {
    WWB b;
    double pool_d[48];
    int pool_d_n;
    int32_t pool_i[32];
    int pool_i_n;
    WWRipFix *fixes;
    int fixes_n, fixes_cap;
    WWBrFix *brs;
    int brs_n, brs_cap;
    int n_ptrs;             /* pointer-table slots used */
    /* Cold-block fixups: offsets of rel32 operands whose target is the shared
       ToInt32 slow path. See ww_emit_coldblocks. */
    int *toi_fix;
    int toi_fix_n, toi_fix_cap;
    int toi_used;           /* this compilation needs the ToInt32 block */
} WWC;

enum {
    PTR_TOINT32 = 0,        /* JS_WhaleToInt32 */
    PTR_FMOD,               /* fmod */
    PTR_PVAL,               /* JS_WhaleVarRefPval */
    PTR_MAX
};

static int ww_reserve(WWC *c, size_t extra)
{
    size_t ncap;

    if (c->b.len + extra <= c->b.cap)
        return 1;
    ncap = c->b.cap ? c->b.cap * 2 : 1024;
    while (ncap < c->b.len + extra)
        ncap *= 2;
    {
        uint8_t *nb = (uint8_t *)realloc(c->b.buf, ncap);

        if (!nb)
            return 0;
        c->b.buf = nb;
        c->b.cap = ncap;
    }
    return 1;
}

/* Reserve n bytes and return the index of the first one. */
static size_t ww_room(WWC *c, size_t n)
{
    if (!ww_reserve(c, n))
        return (size_t)-1;
    {
        size_t at = c->b.len;

        c->b.len += n;
        return at;
    }
}

static int ww_b(WWC *c, uint8_t v)
{
    size_t at = ww_room(c, 1);

    if (at == (size_t)-1)
        return 0;
    c->b.buf[at] = v;
    return 1;
}

static int ww_bytes(WWC *c, const uint8_t *p, size_t n)
{
    size_t at = ww_room(c, n);

    if (at == (size_t)-1)
        return 0;
    memcpy(c->b.buf + at, p, n);
    return 1;
}

static int ww_d32(WWC *c, int32_t v)
{
    uint8_t q[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 24) };

    return ww_bytes(c, q, 4);
}

static int ww_imm64(WWC *c, uint64_t v)
{
    uint8_t q[8];
    int i;

    for (i = 0; i < 8; i++)
        q[i] = (uint8_t)(v >> (8 * i));
    return ww_bytes(c, q, 8);
}

/* ---- register numbers (x86-64 encoding order) ---- */
enum {
    X_RAX = 0, X_RCX, X_RDX, X_RBX, X_RSP, X_RBP, X_RSI, X_RDI,
    X_R8, X_R9, X_R10, X_R11, X_R12, X_R13, X_R14, X_R15
};

static int ww_rex(int w, int r, int x, int b)
{
    return 0x40 | (w << 3) | (r << 2) | (x << 1) | b;
}

/* ---- fixup bookkeeping (all failure paths bail the compile) ---- */
static int ww_add_ripfix(WWC *c, int kind, int idx)
{
    if (c->fixes_n >= c->fixes_cap) {
        int ncap = c->fixes_cap ? c->fixes_cap * 2 : 64;
        WWRipFix *nf = (WWRipFix *)realloc(c->fixes, ncap * sizeof(WWRipFix));

        if (!nf)
            return 0;
        c->fixes = nf;
        c->fixes_cap = ncap;
    }
    c->fixes[c->fixes_n].site = c->b.len;
    c->fixes[c->fixes_n].kind = kind;
    c->fixes[c->fixes_n].idx = idx;
    c->fixes_n++;
    return 1;
}

static int ww_add_brfix(WWC *c, int stmt)
{
    if (c->brs_n >= c->brs_cap) {
        int ncap = c->brs_cap ? c->brs_cap * 2 : 64;
        WWBrFix *nf = (WWBrFix *)realloc(c->brs, ncap * sizeof(WWBrFix));

        if (!nf)
            return 0;
        c->brs = nf;
        c->brs_cap = ncap;
    }
    c->brs[c->brs_n].site = c->b.len;
    c->brs[c->brs_n].stmt = stmt;
    c->brs_n++;
    return 1;
}

static int ww_pool_double(WWC *c, double v)
{
    int i;

    for (i = 0; i < c->pool_d_n; i++)
        if (!memcmp(&c->pool_d[i], &v, 8))
            return i;
    if (c->pool_d_n >= (int)(sizeof(c->pool_d) / sizeof(c->pool_d[0])))
        return -1;
    c->pool_d[c->pool_d_n] = v;
    return c->pool_d_n++;
}

static int ww_pool_int(WWC *c, int32_t v)
{
    int i;

    for (i = 0; i < c->pool_i_n; i++)
        if (c->pool_i[i] == v)
            return i;
    if (c->pool_i_n >= (int)(sizeof(c->pool_i) / sizeof(c->pool_i[0])))
        return -1;
    c->pool_i[c->pool_i_n] = v;
    return c->pool_i_n++;
}

/* ---- instruction encoders ---- */

/* movsd xmm, [rip+pool_double] */
static int ww_load_const_d(WWC *c, int xmm, double v)
{
    int p = ww_pool_double(c, v);

    if (p < 0)
        return 0;
    if (!ww_b(c, 0xF2))
        return 0;
    if (xmm >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 1, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x10))
        return 0;
    if (!ww_b(c, (uint8_t)(0x05 | ((xmm & 7) << 3))))   /* mod=00, rm=101 */
        return 0;
    if (!ww_add_ripfix(c, 1, p))
        return 0;
    return ww_d32(c, 0);
}

/* mov r32, [rip+pool_int] */
static int ww_load_const_i(WWC *c, int gpr, int32_t v)
{
    int p = ww_pool_int(c, v);

    if (p < 0)
        return 0;
    if (gpr >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0x8B))
        return 0;
    if (!ww_b(c, (uint8_t)(0x05 | ((gpr & 7) << 3))))
        return 0;
    if (!ww_add_ripfix(c, 2, p))
        return 0;
    return ww_d32(c, 0);
}

/* scalar double binop, SSE2 two-operand: dst <- dst op src.
   op: 58 add, 5C sub, 59 mul, 5E div (F2 0F op /r).
   Encoding order rule: legacy prefixes (F2/F3/66) first, then REX, then
   the opcode - a REX before the prefix is ignored by the CPU. */
static int ww_fbin(WWC *c, int op, int dst, int src)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (dst >= 8 || src >= 8) {
        if (!ww_b(c, (uint8_t)ww_rex(0, dst >= 8, 0, src >= 8)))
            return 0;
    }
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src & 7)));
}

/* the same binop with a pool constant as the source: `dst <- dst op [rip+k]`.
   The constant then costs no register and no separate `movsd`. In a loop that
   re-runs `k = k + 1` the load was one instruction per trip for a value the
   encoder already knows at compile time. */
static int ww_fbin_mem(WWC *c, int op, int dst, double v)
{
    int p = ww_pool_double(c, v);

    if (p < 0)
        return 0;
    if (!ww_b(c, 0xF2))
        return 0;
    if (dst >= 8 && !ww_b(c, (uint8_t)ww_rex(0, dst >= 8, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    if (!ww_b(c, (uint8_t)(0x05 | ((dst & 7) << 3))))   /* mod=00, rm=101 */
        return 0;
    if (!ww_add_ripfix(c, 1, p))
        return 0;
    return ww_d32(c, 0);
}

/* vmovsd dst, src1, src2 (VEX.NDS.128.F2.0F 10 /r): the AVX layer's
   three-operand move; the encoder the SSE path cannot express. */
static int ww_vmovsd(WWC *c, int dst, int src1, int src2)
{
    /* byte1: R̅(bit7)=~dst.rex, X̅(bit6)=1 (X unused), B̅(bit5)=~src2.rex,
       mmmmm=00001. B̅ was masked with 0x40 (the X slot) before, which decoded
       every src2<8 as +8 - vmovsd read xmm15 garbage as the loop counter. */
    uint8_t b1 = (uint8_t)(0x01 | 0x40
                                 | ((dst & 8) ? 0x00 : 0x80)
                                 | ((src2 & 8) ? 0x00 : 0x20));
    /* byte2: W=0 (WIG), vvvv=~src1, L=0, pp=11 (F2) */
    uint8_t b2 = (uint8_t)(((~src1 & 15) << 3) | 0x03);

    if (!ww_b(c, 0xC4) || !ww_b(c, b1) || !ww_b(c, b2) || !ww_b(c, 0x10))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src2 & 7)));
}

static int ww_movsd_rr(WWC *c, int dst, int src)
{
    if (dst == src)
        return 1;
    if (wwx64_isa.avx)
        return ww_vmovsd(c, dst, src, src);
    if (!ww_b(c, 0xF2))
        return 0;
    if (dst >= 8 || src >= 8) {
        if (!ww_b(c, (uint8_t)ww_rex(0, dst >= 8, 0, src >= 8)))
            return 0;
    }
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x10))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src & 7)));
}

/* ucomisd xmm_a, xmm_b (66 0F 2E /r): unordered sets ZF=PF=CF=1 */
static int ww_ucomis(WWC *c, int a, int b)
{
    if (!ww_b(c, 0x66))
        return 0;
    if (a >= 8 || b >= 8) {
        if (!ww_b(c, (uint8_t)ww_rex(0, a >= 8, 0, b >= 8)))
            return 0;
    }
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2E))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((a & 7) << 3) | (b & 7)));
}

/* cvttsd2si r64, xmm (F2 REX.W 0F 2C /r): INT64_MIN on NaN/Inf/out-of-range */
static int ww_cvttsd2si64(WWC *c, int gpr, int xmm)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(1, gpr >= 8, 0, xmm >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2C))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((gpr & 7) << 3) | (xmm & 7)));
}

/* cvttsd2si r32, xmm (F2 0F 2C /r, no REX.W): only for range-checked inputs */
static int ww_cvttsd2si32(WWC *c, int gpr, int xmm)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(0, gpr >= 8, 0, xmm >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2C))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((gpr & 7) << 3) | (xmm & 7)));
}

/* cvtsi2sd xmm, r32 (F2 0F 2A /r) */
static int ww_cvtsi2sd_rr(WWC *c, int xmm, int gpr)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(0, xmm >= 8, 0, gpr >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2A))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((xmm & 7) << 3) | (gpr & 7)));
}

/* cvtsi2sd xmm, r64 with an r32 source: the 32-bit mov before it zero-extends
   the register, so the 64-bit signed conversion reads 0..2^32-1 exactly. That
   is the range `>>>` produces, and the int32 form would wrap it. */
static int ww_cvtsi2sd_u32(WWC *c, int xmm, int gpr)
{
    if (!ww_b(c, (uint8_t)ww_rex(0, gpr >= 8, 0, gpr >= 8))
        || !ww_b(c, 0x8B)
        || !ww_b(c, (uint8_t)(0xC0 | ((gpr & 7) << 3) | (gpr & 7))))
        return 0;
    if (!ww_b(c, 0xF2)
        || !ww_b(c, (uint8_t)ww_rex(1, xmm >= 8, 0, gpr >= 8))
        || !ww_b(c, 0x0F) || !ww_b(c, 0x2A))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((xmm & 7) << 3) | (gpr & 7)));
}

/* cvtsi2sd xmm, dword [rax] (F2 0F 2A /r, mod=00 rm=rax) */
static int ww_cvtsi2sd_mem_rax(WWC *c, int xmm)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (xmm >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 1, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2A))
        return 0;
    return ww_b(c, (uint8_t)(0x00 | ((xmm & 7) << 3)));
}

/* xorpd xmm, [rip+vec16]: the sign-bit flip behind JS unary minus */
static int ww_negsd(WWC *c, int xmm)
{
    if (!ww_b(c, 0x66))
        return 0;
    if (xmm >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 1, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x57))
        return 0;
    if (!ww_b(c, (uint8_t)(0x05 | ((xmm & 7) << 3))))
        return 0;
    if (!ww_add_ripfix(c, 3, 0))
        return 0;
    return ww_d32(c, 0);
}

/* roundsd xmm_dst, xmm_src, imm8 (66 REX 0F 3A 0B /r ib): the SSE4.2 layer */
static int ww_roundsd(WWC *c, int dst, int src, int imm)
{
    if (!wwx64_isa.sse4_2)
        return 0;
    if (!ww_b(c, 0x66))
        return 0;
    if (dst >= 8 || src >= 8) {
        if (!ww_b(c, (uint8_t)ww_rex(0, dst >= 8, 0, src >= 8)))
            return 0;
    }
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x3A) || !ww_b(c, 0x0B))
        return 0;
    if (!ww_b(c, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src & 7))))
        return 0;
    return ww_b(c, (uint8_t)imm);
}

/* ---- integer encoders ---- */
static int ww_rexed(WWC *c, int rex, int op, int reg, int rm)
{
    if (rex >= 0 && !ww_b(c, (uint8_t)rex))
        return 0;
    if (!ww_b(c, (uint8_t)op))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

/* mov r32, r/m32 (8B /r) - register to register */
static int ww_mov_rr32(WWC *c, int dst, int src)
{
    if (dst == src)
        return 1;
    return ww_rexed(c, ww_rex(0, dst >= 8, 0, src >= 8), 0x8B, dst, src);
}

static int ww_mov_r64_rr(WWC *c, int dst, int src)
{
    if (dst == src)
        return 1;
    return ww_rexed(c, ww_rex(1, dst >= 8, 0, src >= 8), 0x8B, dst, src);
}

static int ww_mov_r32_imm(WWC *c, int gpr, int32_t v)
{
    if (gpr >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, (uint8_t)(0xB8 + (gpr & 7))))
        return 0;
    return ww_d32(c, v);
}

static int ww_mov_r64_imm64(WWC *c, int gpr, uint64_t v)
{
    if (!ww_b(c, (uint8_t)ww_rex(1, 0, 0, gpr >= 8)))
        return 0;
    if (!ww_b(c, (uint8_t)(0xB8 + (gpr & 7))))
        return 0;
    return ww_imm64(c, v);
}

/* 32-bit ALU register-register. op: 01 add, 09 or, 21 and, 29 sub,
   31 xor, 39 cmp, 85 test (reg fields: dst is /r when op reads dst<-dst op src:
   01/09/21/31/85 take reg=src rm=dst; 29/39/8B take reg=dst rm=src). */
static int ww_alu_rr(WWC *c, int op, int a, int b)
{
    int reg, rm;

    if (op == 0x01 || op == 0x09 || op == 0x21 || op == 0x31 || op == 0x85) {
        reg = b; rm = a;        /* a <- a op b */
    } else {
        reg = a; rm = b;        /* a <- a op b (sub/cmp: a - b) */
    }
    return ww_rexed(c, ww_rex(0, reg >= 8, 0, rm >= 8), op, reg, rm);
}

/* 83 /op_ext ib: add /0, or /1, and /4, sub /5, xor /6, cmp /7 */
static int ww_alu_imm8(WWC *c, int op_ext, int dst, int imm8)
{
    if (dst >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0x83))
        return 0;
    if (!ww_b(c, (uint8_t)(0xC0 | (op_ext << 3) | (dst & 7))))
        return 0;
    return ww_b(c, (uint8_t)imm8);
}

static int ww_shift_imm(WWC *c, int op_ext, int dst, int imm)
{
    if (dst >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0xC1))
        return 0;
    if (!ww_b(c, (uint8_t)(0xC0 | (op_ext << 3) | (dst & 7))))
        return 0;
    return ww_b(c, (uint8_t)imm);
}

static int ww_shift_cl(WWC *c, int op_ext, int dst)
{
    if (dst >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0xD3))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | (op_ext << 3) | (dst & 7)));
}

static int ww_not32(WWC *c, int gpr)
{
    if (gpr >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0xF7))
        return 0;
    return ww_b(c, (uint8_t)(0xD0 | (gpr & 7)));        /* /2 */
}

static int ww_idiv_r32(WWC *c, int gpr)
{
    if (gpr >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0xF7))
        return 0;
    return ww_b(c, (uint8_t)(0xF8 | (gpr & 7)));        /* /7 */
}

static int ww_cdq(WWC *c)
{
    return ww_b(c, 0x99);
}

static int ww_xor_rr32(WWC *c, int dst, int src)
{
    return ww_rexed(c, ww_rex(0, dst >= 8, 0, src >= 8), 0x31, dst, src);
}

enum {
    CC_O = 0, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A,
    CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G
};

static int ww_setcc(WWC *c, int cc, int gpr)
{
    if (gpr >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 0, 0, 1)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x90 | cc)))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | (gpr & 7)));
}

/* movzx r32, r8 (0F B6 /r) - the setcc result is an 8-bit value in a GPR */
static int ww_movzx_r32_r8(WWC *c, int dst, int src)
{
    if (!ww_b(c, (uint8_t)ww_rex(0, dst >= 8, 0, src >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0xB6))
        return 0;
    return ww_b(c, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src & 7)));
}

/* jcc/jmp with a recorded fixup to a statement label */
static int ww_jcc_label(WWC *c, int cc, int stmt)
{
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | cc)))
        return 0;
    if (!ww_add_brfix(c, stmt))
        return 0;
    return ww_d32(c, 0);
}

static int ww_jmp_label(WWC *c, int stmt)
{
    if (!ww_b(c, 0xE9))
        return 0;
    if (!ww_add_brfix(c, stmt))
        return 0;
    return ww_d32(c, 0);
}

/* jcc rel8 that skips exactly 6 bytes - the `jp over the je` idiom of
   ordered-equality branches (an unordered compare must fall through) */
static int ww_jp_over6(WWC *c)
{
    if (!ww_b(c, (uint8_t)(0x70 | CC_P)))
        return 0;
    return ww_b(c, 6);
}

/* ---- memory operands relative to rsp (the whole frame) ---- */

/* mov r64, [rsp+d] / mov [rsp+d], r64 (store = 1) */
static int ww_mov64_rsp(WWC *c, int gpr, int32_t disp, int store)
{
    int op = store ? 0x89 : 0x8B;

    if (!ww_b(c, (uint8_t)ww_rex(1, store ? gpr >= 8 : gpr >= 8, 0, 0)))
        return 0;
    if (!ww_b(c, (uint8_t)op))
        return 0;
    /* rm=rsp needs SIB; reg field = gpr (source for store, dest for load) */
    if (disp >= -128 && disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x40 | ((gpr & 7) << 3) | 0x04)))
            return 0;
        if (!ww_b(c, 0x24))
            return 0;
        return ww_b(c, (uint8_t)disp);
    }
    if (!ww_b(c, (uint8_t)(0x80 | ((gpr & 7) << 3) | 0x04)))
        return 0;
    if (!ww_b(c, 0x24))
        return 0;
    return ww_d32(c, disp);
}

/* mov r32, [rsp+d] / mov [rsp+d], r32 (store = 1). The int-resident locals
   are 4 bytes wide in a frame of 8-byte slots, so the 64-bit form above would
   write over the neighbouring slot. */
static int ww_mov32_rsp(WWC *c, int gpr, int32_t disp, int store)
{
    int op = store ? 0x89 : 0x8B;

    if (!ww_b(c, (uint8_t)ww_rex(0, store ? gpr >= 8 : gpr >= 8, 0, 0)))
        return 0;
    if (!ww_b(c, (uint8_t)op))
        return 0;
    if (disp >= -128 && disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x40 | ((gpr & 7) << 3) | 0x04)))
            return 0;
        if (!ww_b(c, 0x24))
            return 0;
        return ww_b(c, (uint8_t)disp);
    }
    if (!ww_b(c, (uint8_t)(0x80 | ((gpr & 7) << 3) | 0x04)))
        return 0;
    if (!ww_b(c, 0x24))
        return 0;
    return ww_d32(c, disp);
}

/* movsd xmm, [rsp+d] / mov [rsp+d], xmm (store = 1) */
static int ww_movsd_rsp(WWC *c, int xmm, int32_t disp, int store)
{
    int op = store ? 0x11 : 0x10;

    if (!ww_b(c, 0xF2))
        return 0;
    if (xmm >= 8 && !ww_b(c, (uint8_t)ww_rex(0, 1, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    if (disp >= -128 && disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x40 | ((xmm & 7) << 3) | 0x04)))
            return 0;
        if (!ww_b(c, 0x24))
            return 0;
        return ww_b(c, (uint8_t)disp);
    }
    if (!ww_b(c, (uint8_t)(0x80 | ((xmm & 7) << 3) | 0x04)))
        return 0;
    if (!ww_b(c, 0x24))
        return 0;
    return ww_d32(c, disp);
}

/* movsd xmm, [r13 + i*8] - the An (unboxed args) array. r13 is an extended
   register: rm=101 without REX.B decodes as rbp (or rip at mod=00) */
static int ww_movsd_arg(WWC *c, int xmm, int32_t byte_disp, int store)
{
    int op = store ? 0x11 : 0x10;

    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(0, xmm >= 8, 0, 1)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    if (byte_disp >= -128 && byte_disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x40 | ((xmm & 7) << 3) | (X_R13 & 7))))
            return 0;
        return ww_b(c, (uint8_t)byte_disp);
    }
    if (!ww_b(c, (uint8_t)(0x80 | ((xmm & 7) << 3) | (X_R13 & 7))))
        return 0;
    return ww_d32(c, byte_disp);
}


/* cmp qword [rax+8], imm8 (the JSValue tag field of a closure cell).

   48 83 /7 ib takes modrm, then disp8, then the immediate. The disp8 was
   missing, so the tag went into the displacement and the next instruction's
   first byte became the immediate - a closure read therefore compiled to a
   comparison against an unrelated value and returned wrong numbers. No case
   in perftest reads a captured variable, which is why it survived. */
static int ww_cmp_cell_tag(WWC *c, int32_t tag)
{
    if (!ww_b(c, 0x48) || !ww_b(c, 0x83))
        return 0;
    if (!ww_b(c, (uint8_t)(0x78 | (7 << 3))))       /* mod=01, reg=/7(cmp), rm=rax */
        return 0;
    if (!ww_b(c, 8))                                /* disp8: the tag field */
        return 0;
    return ww_b(c, (uint8_t)tag);
}

/* call [rip+ptr_slot] - helpers live in a pointer table behind the code */
static int ww_call_ptr(WWC *c, int slot)
{
    if (!ww_b(c, 0xFF))
        return 0;
    if (!ww_b(c, 0x15))                             /* /2 with rm=101 (rip-rel) */
        return 0;
    if (!ww_add_ripfix(c, 0, slot))
        return 0;
    return ww_d32(c, 0);
}

/* call rel32 with a recorded fixup (stmt >= 0: a label stmt; -1: own entry) */
static int ww_call_rel32(WWC *c, int stmt)
{
    if (!ww_b(c, 0xE8))
        return 0;
    if (!ww_add_brfix(c, stmt))
        return 0;
    return ww_d32(c, 0);
}

/* ======================================================================
 * 3. the statement cache (the "AST") and the single bytecode walk
 * ==================================================================== */

/* expression nodes. Numeric domain facts ride on the node: is_int says the
   value is an exact int32 (a bitwise result); is_u32 says it is a uint32
   instead (`>>>`, whose result reaches 2^32-1) and that boxing it has to
   convert unsigned; has_call says evaluating the subtree may call
   (self-recursion, fmod, the ToInt32 slow path) - the emission discipline
   spills live siblings around such nodes. */
enum {
    WN_CONST,     /* double literal: c */
    WN_ICONST,    /* int32 literal: ival - exact in both domains */
    WN_ARG,       /* An[aux] */
    WN_LOC,       /* local aux */
    WN_CREF,      /* closure cell aux: tag-checked numeric read */
    WN_TEMP,      /* materialised value: stack home aux */
    WN_BIN,       /* wb: WB_* over children a, b */
    WN_TOI32,     /* ToInt32 of child a */
    WN_NEG, WN_NOT, WN_LNOT,
    WN_SELF,      /* the self function object: only a call may consume it */
    WN_SELFCALL   /* self-recursive call: argc in aux, arg nodes in call_args */
};

enum {
    WB_ADD, WB_SUB, WB_MUL, WB_DIV, WB_MOD,
    WB_AND, WB_OR, WB_XOR, WB_SHL, WB_SHR, WB_SAR,
    WB_LT, WB_LE, WB_GT, WB_GE, WB_EQ, WB_NE
};
#define WB_IS_CMP(wb) ((wb) >= WB_LT)

/* statements, in bytecode order */
enum {
    WS_LABEL,     /* a branch target; the statements after it start here */
    WS_STORE,     /* local k := node a */
    WS_CONDBR,    /* node a as condition; sense 1 = jump to tgt when true;
                     sense 0 = jump when false */
    WS_BR,        /* unconditional jump to tgt */
    WS_RET,       /* return node a (converted to the double domain) */
    WS_DEOPT,     /* *deopt = 1; return 0 - the shared cold exit */
    WS_MAT        /* emit node a into stack temp home b, drop the result */
};

typedef struct {
    uint8_t op, wb, is_int, is_u32, has_call;
    int16_t a, b;          /* child node ids (-1 = none) */
    int32_t aux;           /* loc / arg / cell / temp index, or selfcall argc */
    int32_t ival;          /* iconst value; selfcall: arg-node arena offset */
    double c;
    int spill_off;         /* frame slot for the call-spill discipline */
    uint16_t size;         /* subtree node count, for the materialise cap */
} WNode;

typedef struct {
    uint8_t op, sense;
    int16_t k;             /* WS_STORE: the local written */
    int a;                 /* node id */
    int tgt;               /* WS_CONDBR/WS_BR: bytecode position of the target */
} WStmt;

#define WW_MAX_STACK   128
#define WW_MAX_LOCALS  128
#define WW_DEFAULT_EXPR_MAX 48

typedef struct {
    const JSWhaleFuncInfo *info;
    /* the cache (freed before whale_wwx64_try returns) */
    WNode *nodes;      int nn, nodes_cap;
    WStmt *stmts;      int ns, stmts_cap;
    int *call_args;    int nargs, call_args_cap;   /* selfcall argument nodes */
    /* bytecode walk state */
    uint8_t *is_target;    /* per bytecode position: a branch lands here */
    int *pos2stmt;         /* per bytecode position: first statement index */
    int *pos_sp;           /* per branch target: the stack depth both paths agree on */
    int len;
    int16_t stk[WW_MAX_STACK];
    int sp;
    int arg_count, var_count;
    unsigned arg_used, cell_used;
    int n_selfcall;
    int fail;
    int expr_max;
    int bail_line;          /* WHALE_WWX64_DBG: where the walk gave up */
    int ns_body;            /* statements before the synthetic epilogue */
} WWT;

static int wn_grow(WWT *w)
{
    if (w->nn < w->nodes_cap)
        return 1;
    w->nodes_cap = w->nodes_cap ? w->nodes_cap * 2 : 256;
    w->nodes = (WNode *)realloc(w->nodes, w->nodes_cap * sizeof(WNode));
    if (!w->nodes)
        return 0;
    return 1;
}

static int wn_new(WWT *w, const WNode *n)
{
    if (!wn_grow(w))
        return -1;
    w->nodes[w->nn] = *n;
    return w->nn++;
}

static int ws_grow(WWT *w)
{
    if (w->ns < w->stmts_cap)
        return 1;
    w->stmts_cap = w->stmts_cap ? w->stmts_cap * 2 : 256;
    w->stmts = (WStmt *)realloc(w->stmts, w->stmts_cap * sizeof(WStmt));
    return w->stmts != NULL;
}

static int ws_new(WWT *w, const WStmt *s)
{
    if (!ws_grow(w))
        return -1;
    w->stmts[w->ns] = *s;
    return w->ns++;
}

static int ws_add(WWT *w, int op, int sense, int k, int a, int tgt)
{
    WStmt s;

    s.op = (uint8_t)op; s.sense = (uint8_t)sense; s.k = (int16_t)k;
    s.a = a; s.tgt = tgt;
    return ws_new(w, &s);
}

static int ww_has_call(uint8_t op)
{
    return op == WN_SELFCALL || op == WN_TOI32;
}

static int wwx64_push_const(WWT *w, int32_t ival, double c, int is_int);

/* The constant value of a node, when it is a literal of either kind.
   Returns 0 when the node is not a constant.

   Having this as one helper matters: WNode splits literals into WN_CONST
   (double) and WN_ICONST (exact int32), and every small literal - including
   `1.0`, `0.0` and `0` - arrives as WN_ICONST because the walk promotes a
   float64 that round-trips through int32. An identity check written against
   WN_CONST therefore never fires for the very constants it is looking for. */
static int wn_const_value(const WNode *n, double *out)
{
    if (n->op == WN_CONST) {
        *out = n->c;
        return 1;
    }
    if (n->op == WN_ICONST) {
        *out = (double)n->ival;
        return 1;
    }
    return 0;
}

/* build a binop node; ToInt32 wrapping for the bitwise family, and the
   materialise cap for trees that would blow up register pressure */
static int wn_bin(WWT *w, int wb, int na, int nb, int sp_pos)
{
    WNode n;
    int is_bit = (wb >= WB_AND && wb <= WB_SAR);
    int is_cmp = WB_IS_CMP(wb);
    WNode *pa = &w->nodes[na], *pb = &w->nodes[nb];
    double ca = 0.0, cb = 0.0;
    int ra = wn_const_value(pa, &ca), rb = wn_const_value(pb, &cb);
    int call = 0, size;

    /* Algebraic identities, applied at node-build time so nothing downstream
       ever sees the operation. The raw bytecode of `s = s * 1.0` is a real
       multiply per iteration, and ident.js is four of them and nothing else.

       Only the exact ones. `x + 0` (-0 + 0 is +0) and `x * 0` (NaN * 0 is
       NaN) change the value and stay. `x * 1`, `1 * x`, `x / 1` and `x - 0`
       are exact for every double including -0, NaN and the infinities
       (x*1 and x/1 return x unchanged; x-0 keeps the sign of a zero x).

       The bitwise family has its own rule because it also crosses domains:
       `x | 0`, `x ^ 0` and the shifts by 0 are ToInt32(x), so they fold to x
       only when x is already an exact int32. `x & 0` is 0 outright - not the
       identity - and is folded to the literal instead. A u32 operand is not
       "already int32" for this purpose: `(x >>> 0) | 0` is -1, not its u32
       reading, so it must not be handed on as it is. */
    if (!is_cmp) {
        if (wb == WB_MUL) {
            if (rb && cb == 1.0)
                return na;
            if (ra && ca == 1.0)
                return nb;
        } else if (wb == WB_DIV) {
            if (rb && cb == 1.0)
                return na;
        } else if (wb == WB_SUB) {
            if (rb && cb == 0.0)
                return na;
        } else if (is_bit && rb) {
            if (wb == WB_AND && cb == 0.0)
                return wwx64_push_const(w, 0, 0.0, 1);
            /* `x & -1` and `x op 0` for the non-shift members of the family
               are the int32 reading of x, so they fold to x only when x already
               is an exact int32. A u32 operand is not (its int32 reading is a
               different double), and `x >>> 0` is that u32 reading itself - so
               >>> always builds a node, whose is_u32 then says how to box it. */
            if (pa->is_int && !pa->is_u32 && wb != WB_SHR
                && (wb == WB_AND ? cb == -1.0 : cb == 0.0))
                return na;
        }
    }

    memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
    n.op = WN_BIN;
    n.wb = (uint8_t)wb;
    if (is_bit) {
        /* operands enter the int domain: ToInt32 unless already int32.
           An iconst (and a bitwise result, which is_int already marks) needs
           no conversion at all - it is exact by construction. */
        if (!pa->is_int && pa->op != WN_ICONST) {
            WNode t;

            memset(&t, 0, sizeof(t)); t.a = -1; t.b = -1;
            t.op = WN_TOI32;
            t.a = (int16_t)na;
            t.has_call = 1;                 /* the slow path may call */
            t.size = (uint16_t)(pa->size + 1);
            na = wn_new(w, &t);
            if (na < 0)
                return -1;
            pa = &w->nodes[na];
        }
        if (!pb->is_int && pb->op != WN_ICONST) {
            WNode t;

            memset(&t, 0, sizeof(t)); t.a = -1; t.b = -1;
            t.op = WN_TOI32;
            t.a = (int16_t)nb;
            t.has_call = 1;
            t.size = (uint16_t)(pb->size + 1);
            nb = wn_new(w, &t);
            if (nb < 0)
                return -1;
            pb = &w->nodes[nb];
        }
        /* The int-domain identities, checked on the WRAPPED operands.
           Both sides are ToInt32/int32 by now, so `a op b` with b the
           absorbing element reduces to the other wrapped operand:

             x | 0, x ^ 0, x << 0, x >> 0, x >>> 0  ->  ToInt32(x)
             x & -1                                 ->  ToInt32(x)
             x & 0                                  ->  0

           This has to happen after the wrapping: `x | 0` where x is an
           ordinary double is ToInt32(x) - not x, and not two conversions.
           C_roundtrip (`s = i | 0`) paid two ToInt32 calls per iteration
           because the pre-wrap fold demanded an int operand and therefore
           never fired. */
        if (rb && cb == 0.0) {
            if (wb == WB_AND)
                return wwx64_push_const(w, 0, 0.0, 1);
            /* Everything but >>> folds to the already-wrapped left operand.
               >>> must build the node: its result is a uint32, and the left
               node does not carry that (0xFFFFFFFF would box as -1). */
            if (wb != WB_SHR && !pa->is_u32)
                return na;
        }
        /* `0 op x` is x for | and ^ only - a shift by a variable count gives
           0, not x. A u32 operand also cannot be handed on as it is: the
           identity result is int32. */
        if (ra && ca == 0.0 && (wb == WB_OR || wb == WB_XOR) && !pb->is_u32)
            return nb;
        if (rb && cb == -1.0 && wb == WB_AND && !pa->is_u32)
            return na;
        if (ra && ca == -1.0 && wb == WB_AND && !pb->is_u32)
            return nb;
    }
    n.a = (int16_t)na;
    n.b = (int16_t)nb;
    n.is_int = (uint8_t)(is_bit || is_cmp); /* bitwise + 0/1 compare results */
    n.is_u32 = (uint8_t)(wb == WB_SHR);     /* >>> leaves the int32 domain */
    call = pa->has_call || pb->has_call || wb == WB_MOD;
    n.has_call = (uint8_t)call;
    size = pa->size + pb->size + 1;
    n.size = (uint16_t)(size > 0xFFFF ? 0xFFFF : size);
    na = wn_new(w, &n);
    if (na < 0)
        return -1;
    if (size > w->expr_max && !is_cmp) {
        /* too wide to keep as registers: materialise now. The tree has no
           control flow, so emitting it on the spot is semantically identical
           to emitting it at its (only) consumption. */
        WStmt m;

        m.op = WS_MAT; m.sense = 0; m.k = 0; m.a = na; m.tgt = sp_pos;
        if (ws_new(w, &m) < 0)
            return -1;
        {
            WNode t;

            memset(&t, 0, sizeof(t)); t.a = -1; t.b = -1;
            t.op = WN_TEMP;
            t.aux = (int32_t)sp_pos;
            /* WS_MAT stores through ww_movsd_rsp, so a temp slot always holds a
               double - never propagate is_int here. Doing so made the temp
               claim an int32 the slot does not carry, and em_dbl then routed it
               to em_int, which has no WN_TEMP case and fell back to em_dbl:
               the two recursed on the same node until the stack ran out. */
            t.size = 1;
            t.size = 1;
            na = wn_new(w, &t);
            if (na < 0)
                return -1;
        }
    }
    return na;
}

static int wn_un(WWT *w, int op, int na, int is_int, int has_call)
{
    WNode n, *pa = &w->nodes[na];

    memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
    n.op = (uint8_t)op;
    n.a = (int16_t)na;
    n.is_int = (uint8_t)is_int;
    n.has_call = (uint8_t)(has_call || pa->has_call);
    n.size = (uint16_t)(pa->size + 1);
    return wn_new(w, &n);
}

/* Does the instruction after `pos` consume the top of stack as a call target?
   The generator keeps the same lookahead (whale_var_ref_feeds_call). */
static int wwx64_feeds_call(const JSWhaleFuncInfo *info, int pos, int sz)
{
    const uint8_t *pc = info->byte_code;
    int len = info->byte_code_len;
    int k = pos + sz, n = 0;

    while (k < len && n < 48) {
        int o = (int)pc[k];
        int s = JS_WhaleOpSize(o);

        switch (o) {
        case OP_call: case OP_call0: case OP_call1: case OP_call2:
        case OP_call3:
            return 1;
        default:
            break;
        }
        if (s <= 0)
            return 0;
        k += s;
        n++;
    }
    return 0;
}

static int wwx64_push(WWT *w, int node)
{
    if (w->sp >= WW_MAX_STACK)
        return 0;
    w->stk[w->sp++] = (int16_t)node;
    return 1;
}

/* Bind the virtual stack to a merge point.

   A one-pass walk over a stack machine has one hard problem: at a branch the
   stack depth and contents of the two paths have to agree, and nothing in the
   linear scan enforces that by itself. Without it `c ? v : acc` lowered as
   "push v, jump to join" then "push acc" on top of the still-present v, and
   the `put_loc` after the join consumed the else arm's node - the then arm's
   value was never stored at all.

   The rule: every branch first spills the WHOLE stack into its slot temps
   (slot i -> off_stack + i*8) and records the depth at the target; every
   label adopts that depth and reads the slots back as WN_TEMP(i). Two paths
   that disagree on the depth are refused rather than guessed at.

   Home-backed nodes (WN_LOC, WN_ARG, WN_CONST, WN_CREF) are spilled too, even
   though they survive control flow on their own. They survive *as themselves*,
   and the two arms of a ternary put different ones in the same slot - v in
   one, acc in the other. Only a slot temp is the same thing on both paths. */
static int wwx64_slot_temp(WWT *w, int slot)
{
    WNode t;

    memset(&t, 0, sizeof(t)); t.a = -1; t.b = -1;
    t.op = WN_TEMP;
    t.aux = (int32_t)slot;
    /* WS_MAT stores through ww_movsd_rsp: a slot temp always holds a double */
    t.size = 1;
    return wn_new(w, &t);
}

static int wwx64_merge_at(WWT *w, int t, int arriving_dead)
{
    int i;

    if (arriving_dead) {
        /* every predecessor already spilled into the slot temps, so adopt the
           depth they agreed on and read the slots back */
        if (w->pos_sp[t] < 0)
            return 0;           /* a label no reachable branch jumps to */
        w->sp = w->pos_sp[t];
        for (i = 0; i < w->sp; i++)
            w->stk[i] = (int16_t)wwx64_slot_temp(w, i);
        return 1;
    }
    if (w->pos_sp[t] < 0)
        w->pos_sp[t] = w->sp;
    else if (w->pos_sp[t] != w->sp)
        return 0;               /* the paths disagree: not a mergeable shape */
    for (i = 0; i < w->sp; i++) {
        int nd = w->stk[i];

        if (w->nodes[nd].op == WN_TEMP && w->nodes[nd].aux == i)
            continue;           /* already home */
        /* One store per slot, never deduped across slots: slot i has to hold
           slot i's value, or the label's WN_TEMP(i) reads a stale slot. A
           call-bearing tree shared by two slots is already a temp by the time
           it gets here - OP_dup materialises it at the dup site. */
        if (ws_add(w, WS_MAT, 0, 0, nd, i) < 0)
            return 0;
        w->stk[i] = (int16_t)wwx64_slot_temp(w, i);
    }
    return 1;
}

static int wwx64_push_const(WWT *w, int32_t ival, double c, int is_int)
{
    WNode n;

    memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
    n.op = is_int ? WN_ICONST : WN_CONST;
    n.is_int = (uint8_t)(is_int ? 1 : 0);
    n.ival = ival;
    n.c = c;
    n.size = 1;
    return wn_new(w, &n);
}

/* The one-pass walk. Returns 1 when the whole body lowered, 0 on anything
   outside the numeric-leaf subset (the caller falls back to TinyCC). */
static int wwx64_walk(WWT *w)
{
    const JSWhaleFuncInfo *info = w->info;
    const uint8_t *pc = info->byte_code;
    int len = info->byte_code_len;
    int pos = 0, dead = 0;
    int entry;

    w->len = len;
    w->is_target = (uint8_t *)calloc((size_t)len + 1, 1);
    w->pos2stmt = (int *)malloc(((size_t)len + 1) * sizeof(int));
    w->pos_sp = (int *)malloc(((size_t)len + 1) * sizeof(int));
    if (!w->is_target || !w->pos2stmt || !w->pos_sp)
        return 0;
    memset(w->pos2stmt, -1, ((size_t)len + 1) * sizeof(int));
    memset(w->pos_sp, -1, ((size_t)len + 1) * sizeof(int));

    /* pre-scan: branch targets and their shapes. The loop table from the
       compiler (info->loops) already knows the back edges; the emitter just
       needs the target set, which is what compute_stack_size walks too. */
    {
        int q = 0;

        while (q < len) {
            int o = (int)pc[q];
            int s = JS_WhaleOpSize(o);
            int t = -1;

            if (s <= 0)
                return 0;
            if (o == OP_goto8 || o == OP_if_false8 || o == OP_if_true8) {
                if (q + 1 < len)
                    t = q + 1 + (int8_t)pc[q + 1];
            } else if (o == OP_goto16) {
                if (q + 2 < len)
                    t = q + 1 + (int16_t)((uint32_t)pc[q + 1]
                                          | ((uint32_t)pc[q + 2] << 8));
            } else if (o == OP_goto || o == OP_if_false || o == OP_if_true) {
                if (q + 4 < len) {
                    uint32_t u = (uint32_t)pc[q + 1]
                        | ((uint32_t)pc[q + 2] << 8)
                        | ((uint32_t)pc[q + 3] << 16)
                        | ((uint32_t)pc[q + 4] << 24);

                    t = q + 1 + (int32_t)u;
                }
            }
            if (t >= 0 && t < len)
                w->is_target[t] = 1;
            q += s;
        }
    }

    /* statement 0 is the entry label; prologue definitions attach to it */
    entry = ws_add(w, WS_LABEL, 0, 0, 0, 0);
    if (entry < 0)
        return 0;
    if (len > 0)
        w->pos2stmt[0] = entry;

    while (pos < len) {
        int op = (int)pc[pos];
        int sz = JS_WhaleOpSize(op);
        int stmt_at;

        if (sz <= 0 || pos + sz > len)
            return 0;
        /* Bind the virtual stack at a branch target. The spill statements must
           go BEFORE the label: the falling-through path runs them, the jumping
           path lands after them and must not re-run the other arm's stores. */
        if (w->is_target[pos]) {
            int arriving_dead = dead;
            int have_label = (pos == 0) || w->pos2stmt[pos] >= 0;

            if (!wwx64_merge_at(w, pos, arriving_dead))
                return 0;
            if (arriving_dead && w->pos_sp[pos] >= 0)
                dead = 0;
            if (!have_label) {
                int lb = ws_add(w, WS_LABEL, 0, 0, 0, 0);

                if (lb < 0)
                    return 0;
                w->pos2stmt[pos] = lb;
            }
        }
        if (dead) {
            pos += sz;
            continue;
        }
        if (w->pos2stmt[pos] < 0)
            w->pos2stmt[pos] = w->ns;

        switch (op) {
        case OP_push_minus1:
            if (!wwx64_push(w, wwx64_push_const(w, -1, -1.0, 1)))
                return 0;
            break;
        case OP_push_0: case OP_push_1: case OP_push_2: case OP_push_3:
        case OP_push_4: case OP_push_5: case OP_push_6: case OP_push_7:
            if (!wwx64_push(w, wwx64_push_const(w, op - OP_push_0,
                                                       0.0, 1)))
                return 0;
            break;
        case OP_push_i8: case OP_push_i16: case OP_push_i32: {
            int32_t v = 0;

            if (op == OP_push_i8)
                v = (int8_t)pc[pos + 1];
            else if (op == OP_push_i16)
                v = (int16_t)((uint32_t)pc[pos + 1]
                              | ((uint32_t)pc[pos + 2] << 8));
            else {
                v = (int32_t)((uint32_t)pc[pos + 1]
                              | ((uint32_t)pc[pos + 2] << 8)
                              | ((uint32_t)pc[pos + 3] << 16)
                              | ((uint32_t)pc[pos + 4] << 24));
            }
            if (!wwx64_push(w, wwx64_push_const(w, v, (double)v, 1)))
                return 0;
            break;
        }
        case OP_push_const: case OP_push_const8: {
            int idx = (op == OP_push_const)
                ? (int)((uint32_t)pc[pos + 1] | ((uint32_t)pc[pos + 2] << 8)
                        | ((uint32_t)pc[pos + 3] << 16)
                        | ((uint32_t)pc[pos + 4] << 24))
                : (int)pc[pos + 1];
            JSValue v;
            int tag;

            if (idx < 0 || idx >= info->cpool_count)
                return 0;
            v = info->cpool[idx];
            tag = JS_VALUE_GET_TAG(v);
            if (tag == JS_TAG_INT) {
                if (!wwx64_push(w, wwx64_push_const(w,
                        JS_VALUE_GET_INT(v), 0.0, 1)))
                    return 0;
            } else if (tag == JS_TAG_FLOAT64) {
                double d = JS_VALUE_GET_FLOAT64(v);
                int32_t iv;
                /* an exact small integer literal is an iconst: it feeds the
                   bitwise domain and keeps floatlit honest (the value must
                   round-trip through int32 exactly) */
                if (d >= -2147483648.0 && d <= 2147483647.0
                    && (iv = (int32_t)d, (double)iv == d))
                    {
                        if (!wwx64_push(w, wwx64_push_const(w, iv, d, 1)))
                            return 0;
                    }
                else if (!wwx64_push(w, wwx64_push_const(w, 0, d, 0)))
                    return 0;
            } else {
                return 0;   /* a string, an object: outside the double domain */
            }
            break;
        }
        case OP_push_true: case OP_push_false:
            if (!wwx64_push(w, wwx64_push_const(w,
                    op == OP_push_true ? 1 : 0,
                    op == OP_push_true ? 1.0 : 0.0, 1)))
                return 0;
            break;
        case OP_get_loc0: case OP_get_loc1: case OP_get_loc2:
        case OP_get_loc3:
        case OP_get_loc8: case OP_get_loc: {
            /* The index form is decided by the opcode, and the `_8` variants
               sit BELOW the `_0.._3` ones in the opcode table (get_loc8 = 199,
               get_loc0 = 203). So `op <= OP_get_loc3` is true for get_loc8 and
               the subtraction yields a negative index - every function with a
               local beyond slot 3 was declined on the spot. Anchor the range
               from both sides. */
            int k = (op >= OP_get_loc0 && op <= OP_get_loc3) ? op - OP_get_loc0
                : (op == OP_get_loc8) ? (int)pc[pos + 1]
                : (int)((uint32_t)pc[pos + 1] | ((uint32_t)pc[pos + 2] << 8));

            if (k < 0 || k >= w->var_count)
                return 0;
            {
                WNode n;

                memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
                n.op = WN_LOC; n.aux = (int32_t)k; n.size = 1;
                if (!wwx64_push(w, wn_new(w, &n)))
                    return 0;
            }
            break;
        }
        case OP_get_loc0_loc1: {
            WNode n;

            memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
            n.op = WN_LOC; n.aux = 0; n.size = 1;
            if (!wwx64_push(w, wn_new(w, &n)))
                return 0;
            n.aux = 1;
            if (!wwx64_push(w, wn_new(w, &n)))
                return 0;
            break;
        }
        case OP_put_loc0: case OP_put_loc1: case OP_put_loc2:
        case OP_put_loc3:
        case OP_put_loc8: case OP_put_loc: {
            int k, nd;

            k = (op >= OP_put_loc0 && op <= OP_put_loc3) ? op - OP_put_loc0
                : (op == OP_put_loc8) ? (int)pc[pos + 1]
                : (int)((uint32_t)pc[pos + 1] | ((uint32_t)pc[pos + 2] << 8));
            if (k < 0 || k >= w->var_count || w->sp < 1)
                return 0;
            nd = w->stk[--w->sp];
            /* `x = x` stores nothing. This is not a curiosity: after the
               identities fold, every `s = s * 1.0` in ident.js becomes
               exactly this, and emitting it costs a copy (or a store/load
               pair when the local is memory-resident) per trip for no
               effect. Folded here rather than at the identity site because
               a self-store can also arrive from the source text. */
            if (w->nodes[nd].op == WN_LOC && w->nodes[nd].aux == k)
                break;
            if (ws_add(w, WS_STORE, 0, k, nd, 0) < 0)
                return 0;
            break;
        }
        case OP_set_loc0: case OP_set_loc1: case OP_set_loc2:
        case OP_set_loc3:
        case OP_set_loc8: case OP_set_loc: {
            int k, nd;
            WNode n;

            k = (op >= OP_set_loc0 && op <= OP_set_loc3) ? op - OP_set_loc0
                : (op == OP_set_loc8) ? (int)pc[pos + 1]
                : (int)((uint32_t)pc[pos + 1] | ((uint32_t)pc[pos + 2] << 8));
            if (k < 0 || k >= w->var_count || w->sp < 1)
                return 0;
            nd = w->stk[--w->sp];
            if (!(w->nodes[nd].op == WN_LOC && w->nodes[nd].aux == k))
                if (ws_add(w, WS_STORE, 0, k, nd, 0) < 0)
                    return 0;
            memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
            n.op = WN_LOC; n.aux = (int32_t)k; n.size = 1;
            if (!wwx64_push(w, wn_new(w, &n)))
                return 0;
            break;
        }
        case OP_get_arg0: case OP_get_arg1: case OP_get_arg2:
        case OP_get_arg3: case OP_get_arg: {
            int k = (op <= OP_get_arg3) ? op - OP_get_arg0
                : (int)((uint32_t)pc[pos + 1] | ((uint32_t)pc[pos + 2] << 8));
            WNode n;

            if (k < 0 || k >= w->arg_count)
                return 0;
            w->arg_used |= 1u << k;
            memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
            n.op = WN_ARG; n.aux = (int32_t)k; n.size = 1;
            if (!wwx64_push(w, wn_new(w, &n)))
                return 0;
            break;
        }
        case OP_add: case OP_sub: case OP_mul: case OP_div: case OP_mod:
        case OP_lt: case OP_lte: case OP_gt: case OP_gte:
        case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
        case OP_and: case OP_or: case OP_xor:
        case OP_shl: case OP_shr: case OP_sar: {
            int wb, na, nb;

            if (w->sp < 2)
                return 0;
            nb = w->stk[--w->sp];
            na = w->stk[--w->sp];
            switch (op) {
            case OP_add: wb = WB_ADD; break;
            case OP_sub: wb = WB_SUB; break;
            case OP_mul: wb = WB_MUL; break;
            case OP_div: wb = WB_DIV; break;
            case OP_mod: wb = WB_MOD; break;
            case OP_lt: wb = WB_LT; break;
            case OP_lte: wb = WB_LE; break;
            case OP_gt: wb = WB_GT; break;
            case OP_gte: wb = WB_GE; break;
            case OP_eq: case OP_strict_eq: wb = WB_EQ; break;
            case OP_neq: case OP_strict_neq: wb = WB_NE; break;
            case OP_and: wb = WB_AND; break;
            case OP_or: wb = WB_OR; break;
            case OP_xor: wb = WB_XOR; break;
            case OP_shl: wb = WB_SHL; break;
            case OP_shr: wb = WB_SHR; break;
            default: wb = WB_SAR; break;
            }
            if (!wwx64_push(w, wn_bin(w, wb, na, nb, w->sp)))
                return 0;
            break;
        }
        case OP_neg: case OP_plus: case OP_not: case OP_lnot: {
            int na;

            if (w->sp < 1)
                return 0;
            na = w->stk[--w->sp];
            if (op == OP_plus) {
                /* unary + on a number is the identity */
                if (!wwx64_push(w, na))
                    return 0;
            } else if (op == OP_neg) {
                if (!wwx64_push(w, wn_un(w, WN_NEG, na, 0, 0)))
                    return 0;
            } else if (op == OP_not) {
                /* ~x: BITWISE not, int32 domain (WN_LNOT emits not32) */
                if (!wwx64_push(w, wn_un(w, WN_LNOT, na, 1, 0)))
                    return 0;
            } else {
                /* !x: LOGICAL not - falsy is 0 or NaN, exactly ZF after
                   ucomisd against 0.0 (WN_NOT emits that) */
                if (!wwx64_push(w, wn_un(w, WN_NOT, na, 1, 1)))
                    return 0;
            }
            break;
        }
        case OP_inc_loc: case OP_dec_loc: {
            int k = (int)pc[pos + 1], na;
            WNode loc, one;

            if (k < 0 || k >= w->var_count)
                return 0;
            memset(&loc, 0, sizeof(loc)); loc.a = -1; loc.b = -1;
            loc.op = WN_LOC; loc.aux = (int32_t)k; loc.size = 1;
            na = wn_new(w, &loc);
            if (na < 0)
                return 0;
            memset(&one, 0, sizeof(one)); one.a = -1; one.b = -1;
            one.op = WN_ICONST; one.ival = 1; one.is_int = 1; one.size = 1;
            {
                int nb = wn_new(w, &one);

                if (nb < 0)
                    return 0;
                if (ws_add(w, WS_STORE, 0, k,
                           wn_bin(w, op == OP_inc_loc ? WB_ADD : WB_SUB,
                                  na, nb, w->sp), 0) < 0)
                    return 0;
            }
            break;
        }
        case OP_add_loc: {
            int k = (int)pc[pos + 1], na, nb;

            if (k < 0 || k >= w->var_count || w->sp < 1)
                return 0;
            nb = w->stk[--w->sp];
            {
                WNode loc;

                memset(&loc, 0, sizeof(loc)); loc.a = -1; loc.b = -1;
                loc.op = WN_LOC; loc.aux = (int32_t)k; loc.size = 1;
                na = wn_new(w, &loc);
            }
            if (na < 0)
                return 0;
            if (ws_add(w, WS_STORE, 0, k, wn_bin(w, WB_ADD, na, nb, w->sp), 0) < 0)
                return 0;
            break;
        }
        case OP_goto8: case OP_goto16: case OP_goto: {
            int t;

            if (op == OP_goto8)
                t = pos + 1 + (int8_t)pc[pos + 1];
            else if (op == OP_goto16)
                t = pos + 1 + (int16_t)((uint32_t)pc[pos + 1]
                                        | ((uint32_t)pc[pos + 2] << 8));
            else {
                t = pos + 1 + (int32_t)((uint32_t)pc[pos + 1]
                    | ((uint32_t)pc[pos + 2] << 8)
                    | ((uint32_t)pc[pos + 3] << 16)
                    | ((uint32_t)pc[pos + 4] << 24));
            }
            if (t < 0 || t >= len)
                return 0;
            if (!wwx64_merge_at(w, t, 0))
                return 0;
            if (ws_add(w, WS_BR, 0, 0, 0, t) < 0)
                return 0;
            dead = 1;
            break;
        }
        case OP_if_false8: case OP_if_false:
        case OP_if_true8: case OP_if_true: {
            int t, nd;

            if (w->sp < 1)
                return 0;
            nd = w->stk[--w->sp];
            if (op == OP_if_false8 || op == OP_if_true8)
                t = pos + 1 + (int8_t)pc[pos + 1];
            else
                t = pos + 1 + (int32_t)((uint32_t)pc[pos + 1]
                    | ((uint32_t)pc[pos + 2] << 8)
                    | ((uint32_t)pc[pos + 3] << 16)
                    | ((uint32_t)pc[pos + 4] << 24));
            if (t < 0 || t >= len)
                return 0;
            if (!wwx64_merge_at(w, t, 0))
                return 0;
            if (ws_add(w, WS_CONDBR, op == OP_if_true || op == OP_if_true8,
                       0, nd, t) < 0)
                return 0;
            break;
        }
        case OP_drop: {
            int nd;

            if (w->sp < 1)
                return 0;
            nd = w->stk[--w->sp];
            /* a dropped tree with no calls computes nothing; a dropped call
               must still run (JS evaluates it) */
            if (w->nodes[nd].has_call) {
                if (ws_add(w, WS_MAT, 0, 0, nd, w->sp) < 0)
                    return 0;
            }
            break;
        }
        case OP_dup: case OP_nip: case OP_nip1: {
            if (op == OP_dup) {
                int nd;

                if (w->sp < 1 || w->sp >= WW_MAX_STACK)
                    return 0;
                nd = w->stk[w->sp - 1];
                if (w->nodes[nd].has_call
                    && w->nodes[nd].op != WN_TEMP) {
                    /* a call-bearing tree evaluated once, shared twice */
                    if (ws_add(w, WS_MAT, 0, 0, nd, w->sp - 1) < 0)
                        return 0;
                    {
                        WNode t;

                        memset(&t, 0, sizeof(t)); t.a = -1; t.b = -1;
                        t.op = WN_TEMP;
                        t.aux = (int32_t)(w->sp - 1);
                        /* the slot is written as a double by WS_MAT */
                        t.size = 1;
                        t.size = 1;
                        nd = wn_new(w, &t);
                        if (nd < 0)
                            return 0;
                    }
                    w->stk[w->sp - 1] = (int16_t)nd;
                }
                w->stk[w->sp] = w->stk[w->sp - 1];
                w->sp++;
            } else {
                int idx = (op == OP_nip) ? w->sp - 2 : w->sp - 3;
                int nd;

                if (idx < 0)
                    return 0;
                nd = w->stk[idx];
                if (w->nodes[nd].has_call) {
                    if (ws_add(w, WS_MAT, 0, 0, nd, idx) < 0)
                        return 0;
                    w->stk[idx] = (int16_t)nd;  /* now a temp: safe to drop */
                }
                /* compact the removed slot away */
                for (; idx < w->sp - 1; idx++)
                    w->stk[idx] = w->stk[idx + 1];
                w->sp--;
            }
            break;
        }
        case OP_return: {
            int nd;

            if (w->sp < 1)
                return 0;
            nd = w->stk[--w->sp];
            if (ws_add(w, WS_RET, 0, 0, nd, 0) < 0)
                return 0;
            dead = 1;
            break;
        }
        case OP_return_undef:
            return 0;   /* not a numeric-leaf return (the C path keeps it) */
        case OP_get_var_ref0: case OP_get_var_ref1: case OP_get_var_ref2:
        case OP_get_var_ref3: case OP_get_var_ref: {
            int idx = (op == OP_get_var_ref) ? (int)((uint32_t)pc[pos + 1]
                | ((uint32_t)pc[pos + 2] << 8)) : op - OP_get_var_ref0;
            WNode n;

            if (idx < 0 || idx >= 4)
                return 0;
            if (!wwx64_feeds_call(info, pos, sz)) {
                /* a captured variable read as a number, through its cell */
                w->cell_used |= 1u << idx;
                memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
                n.op = WN_CREF; n.aux = (int32_t)idx; n.size = 1;
                if (!wwx64_push(w, wn_new(w, &n)))
                    return 0;
                break;
            }
            if (!whale_assume_self)
                return 0;   /* the other reading: a closure-slot call target;
                               that reading belongs to the TinyCC path */
            memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
            n.op = WN_SELF; n.size = 1;
            if (!wwx64_push(w, wn_new(w, &n)))
                return 0;
            break;
        }
        case OP_call0: case OP_call1: case OP_call2: case OP_call3:
        case OP_call: {
            int argc = (op == OP_call) ? (int)((uint32_t)pc[pos + 1]
                | ((uint32_t)pc[pos + 2] << 8)) : op - OP_call0;
            int func_slot = w->sp - 1 - argc;
            WNode n;
            int i, nd;

            if (func_slot < 0 || argc < 0)
                return 0;
            if (w->nodes[w->stk[func_slot]].op != WN_SELF)
                return 0;   /* only self-recursion is in the numeric subset */
            for (i = 0; i < argc; i++) {
                if (w->nodes[w->stk[func_slot + 1 + i]].op == WN_SELF)
                    return 0;
            }
            memset(&n, 0, sizeof(n)); n.a = -1; n.b = -1;
            n.op = WN_SELFCALL;
            n.aux = (int32_t)argc;
            n.ival = w->nargs;                  /* arg-node arena offset */
            n.has_call = 1;
            n.size = (uint16_t)(argc + 1);
            for (i = 0; i < argc; i++) {
                /* the argument arena grows by argc; keep the ids */
                if (w->nargs + argc > w->call_args_cap) {
                    int ncap = w->call_args_cap ? w->call_args_cap * 2 : 16;

                    while (ncap < w->nargs + argc)
                        ncap *= 2;
                    w->call_args = (int *)realloc(w->call_args,
                                                  ncap * sizeof(int));
                    if (!w->call_args)
                        return 0;
                    w->call_args_cap = ncap;
                }
                nd = w->stk[func_slot + 1 + i];
                w->call_args[w->nargs + i] = nd;
                if (w->nodes[nd].has_call)
                    n.has_call = 1;
            }
            w->nargs += argc;
            w->n_selfcall++;
            nd = wn_new(w, &n);
            if (nd < 0)
                return 0;
            w->stk[func_slot] = (int16_t)nd;
            w->sp = func_slot + 1;
            break;
        }
        default:
            /* Name the opcode in a debug build: `gen_ok=0 at line N` says which
               arm gave up, which opcode it was is what tells you whether the
               gap is one instruction or a whole feature. */
            if (wwx64_dbg_env("WHALE_WWX64_DBG"))
                fprintf(stderr, "[wwx64-walk] no case for op=%d pos=%d\n", op, pos);
            return 0;   /* anything else: the TinyCC path lowers it */
        }
        pos += sz;
    }
    return w->fail ? 0 : 1;
}



/* Is this subtree a compile-time double? `*out` receives the value.
   Only + - * / over literals (and locals already folded into literals):
   the runtime evaluates WN_BIN strictly as `a op b` in the double domain,
   so evaluating the same tree here in the same order gives the same bits.
   Integer-flagged nodes are refused outright - their arithmetic can wrap,
   and a wrapped value is not something to bake in silently. */
static int wn_eval_const(WWT *w, int id, double *out)
{
    WNode *n;
    double x, y;

    if (id < 0 || id >= w->nn)
        return 0;
    n = &w->nodes[id];
    if (n->op == WN_CONST) {
        *out = n->c;
        return 1;
    }
    if (n->op == WN_ICONST) {
        if (n->is_int && n->ival != (int32_t)(double)n->ival)
            return 0;
        *out = (double)n->ival;
        return 1;
    }
    if (n->op != WN_BIN || n->is_int || n->has_call || WB_IS_CMP(n->wb))
        return 0;
    if (!wn_eval_const(w, n->a, &x) || !wn_eval_const(w, n->b, &y))
        return 0;
    switch (n->wb) {
    case WB_ADD: *out = x + y; break;
    case WB_SUB: *out = x - y; break;
    case WB_MUL: *out = x * y; break;
    case WB_DIV: *out = x / y; break;
    default: return 0;
    }
    return 1;
}

/* Collapse every statement whose whole value is a compile-time double into a
   single literal. With wwx64_fold_const_locals this is what closes nested's
   gap: the locals become literals, then the expression over them becomes one
   constant, and the loop body is left with the counter alone - which is
   exactly the shape TinyCC reaches by folding during generation. */
static void wwx64_fold_const_stmts(WWT *w)
{
    int i;

    for (i = 0; i < w->ns; i++) {
        WStmt *s = &w->stmts[i];
        double v;

        if (s->op != WS_STORE && s->op != WS_RET && s->op != WS_MAT)
            continue;
        if (s->a < 0 || s->a >= w->nn)
            continue;
        if (w->nodes[s->a].op == WN_CONST || w->nodes[s->a].op == WN_ICONST)
            continue;                 /* already a literal */
        if (!wn_eval_const(w, s->a, &v))
            continue;
        {
            WNode n;

            memset(&n, 0, sizeof(n));
            n.a = -1; n.b = -1;
            n.op = WN_CONST;
            n.c = v;
            n.size = 1;
            s->a = wn_new(w, &n);
        }
    }
}

/* ---- constant propagation for locals that never change ----

   `var a = 1.5, b = 2.5; for (...) s = ((a+b)*c ...)` is a shape
   nested.js has and TinyCC wins on outright: the generator folds those
   locals into literals before emitting, so its loop body is one store.
   This emitter walks the bytecode and re-evaluates the whole expression
   every trip - measured 99ms against 16ms.

   The fold is deliberately narrow. A local qualifies only when

     - it has exactly ONE definition in the whole function,
     - that definition stores a literal (WN_CONST / WN_ICONST), and
     - the definition sits before the first branch target, i.e. in the
       straight-line prologue, so it cannot run again after a back edge.

   Anything else keeps its WN_LOC read and the ordinary code path. A wrong
   answer here would be silent, so the three conditions are checked rather
   than approximated. */
static void wwx64_fold_const_locals(WWT *w)
{
    int *cval = NULL;          /* per local: node id of the constant, or -1 */
    int i, first_target = w->len;

    for (i = 0; i < w->len; i++) {
        if (w->is_target[i]) {
            first_target = i;
            break;
        }
    }
    /* -1 = no definition seen yet, -2 = seen but not a usable literal,
       >= 0 = the node id of the literal. Three states, not two: with -1
       meaning both "unseen" and "unusable" a local that is first assigned a
       non-literal and later a literal would classify as constant, and the
       rewrite below would bake the second value into the first use. */
    cval = (int *)malloc((size_t)(w->var_count > 0 ? w->var_count : 1) * sizeof(int));
    if (!cval)
        return;
    for (i = 0; i < w->var_count; i++)
        cval[i] = -1;

    /* exactly one definition, and it is a literal */
    for (i = 0; i < w->ns; i++) {
        WStmt *s = &w->stmts[i];
        WNode *n;

        if (s->op != WS_STORE)
            continue;
        if (s->k < 0 || s->k >= w->var_count)
            continue;
        if (cval[s->k] != -1) {
            cval[s->k] = -2;           /* a second definition: give up */
            continue;
        }
        n = (s->a >= 0 && s->a < w->nn) ? &w->nodes[s->a] : NULL;
        if (!n || (n->op != WN_CONST && n->op != WN_ICONST)) {
            cval[s->k] = -2;           /* a non-literal definition: give up */
            continue;
        }
        /* the defining statement has to be in the straight-line prologue */
        if (w->pos2stmt[0] >= 0 && first_target < w->len) {
            int stmt_at = -1;
            int q;

            for (q = 0; q < w->len; q++) {
                if (w->pos2stmt[q] == i) {
                    stmt_at = q;
                    break;
                }
            }
            if (stmt_at < 0 || stmt_at >= first_target) {
                cval[s->k] = -1;
                continue;
            }
        }
        cval[s->k] = s->a;
    }

    /* rewrite the reads */
    for (i = 0; i < w->nn; i++) {
        WNode *n = &w->nodes[i];

        if (n->op != WN_LOC || n->aux < 0 || n->aux >= w->var_count)
            continue;
        if (cval[n->aux] < 0)
            continue;
        *n = w->nodes[cval[n->aux]];   /* same value, now a literal */
    }
    free(cval);
}

/* ======================================================================
 * 4. def/use facts, reaching definitions, and the extended linear scan
 * ==================================================================== */

/* Pseudo-local id space: locals first, then args, then the four closure
   cells. Every one of them is a value the ELS may cache in a callee-saved
   xmm; the "home" is the frame slot (locals), the An entry (args) or the
   cell pointer slot (cells). */
#define WW_POOL_REGS 8           /* xmm6..xmm13 */
#define WW_POOL_FIRST 6

typedef struct {
    /* per pseudo-local */
    int ndefs;
    int ndefs_cap;
    int *def_stmt;               /* statement that defines it */
    int *def_site;               /* global site id */
    int nuses;
    int nuses_cap;
    int *use_stmt;
    int *use_node;               /* node id of the use (for group lookup) */
} WWLocal;

typedef struct {
    int lo, hi;
    int local;
} WWRange;

typedef struct {
    int lo, hi;
    int reg;                    /* xmm index, or -1 = memory-resident */
    int local;
    int id;                     /* pre-sort index: the id store_group names */
} WWGroup;

typedef struct {
    WWT *w;
    int nlocal;                  /* pseudo-local count */
    int nstmt;
    int nsite;
    uint64_t *reach;             /* per statement: reaching def sites */
    WWLocal *loc;
    int *site_local;             /* site -> pseudo-local, for gen/kill */
    int *site_loc;               /* site -> pseudo-local */
    uint64_t *kill;              /* per statement: same-local sites killed */
    uint64_t *gen;               /* per statement */
    /* ELS results */
    WWGroup *groups;             /* per pseudo-local, ordered by lo */
    int ngroup;
    int *node_reg;               /* per node id: the group reg for its use,
                                    or -1 (also covers memory-resident) */
    int *node_group;             /* per node id: group index */
    int *store_group;            /* per statement: the group a STORE feeds */
    uint8_t *loc_is_int;         /* per pseudo-local: every definition is an
                                    exact int32, so the home slot holds an
                                    int32 and reads need no conversion */
    int xmm_used_mask;           /* callee-saved pool regs to save */
    int spilled_groups;
} WWAn;

static int ww_popcount(unsigned v)
{
    int n = 0;

    while (v) {
        n += (int)(v & 1);
        v >>= 1;
    }
    return n;
}

static int wwan_init(WWAn *a, WWT *w)
{
    int arg_count = w->arg_count;

    memset(a, 0, sizeof(*a));
    a->w = w;
    a->nstmt = w->ns;
    a->nlocal = w->var_count + arg_count + 4;
    if (a->nstmt <= 0 || a->nstmt > 8192 || a->nlocal > 1024)
        return 0;
    a->loc = (WWLocal *)calloc((size_t)a->nlocal, sizeof(WWLocal));
    /* site_local and site_loc are sized by the site count, which is only known
       after wwx64_collect: see the allocation beside the site numbering. An
       allocation here was both the wrong size (nsite is still 0) and a leak,
       since that same pointer was replaced before anything freed it. */
    a->node_reg = (int *)malloc((size_t)(w->nn + 1) * sizeof(int));
    a->node_group = (int *)malloc((size_t)(w->nn + 1) * sizeof(int));
    a->store_group = (int *)malloc((size_t)a->nstmt * sizeof(int));
    a->loc_is_int = (uint8_t *)calloc((size_t)a->nlocal, 1);
    if (!a->loc || !a->node_reg || !a->node_group
        || !a->store_group || !a->loc_is_int)
        return 0;
    memset(a->node_reg, -1, (size_t)(w->nn + 1) * sizeof(int));
    {
        int i;

        for (i = 0; i < w->nn; i++)
            a->node_group[i] = -1;
        for (i = 0; i < a->nstmt; i++)
            a->store_group[i] = -1;
    }
    return 1;
}

static void ww_loc_add_def(WWAn *a, int local, int stmt)
{
    WWLocal *l = &a->loc[local];

    if (l->ndefs >= l->ndefs_cap) {
        int ncap = l->ndefs_cap ? l->ndefs_cap * 2 : 4;

        l->def_stmt = (int *)realloc(l->def_stmt, ncap * sizeof(int));
        l->def_site = (int *)realloc(l->def_site, ncap * sizeof(int));
        if (!l->def_stmt || !l->def_site) {
            a->w->fail = 1;
            return;
        }
        l->ndefs_cap = ncap;
    }
    l->def_stmt[l->ndefs] = stmt;
    l->def_site[l->ndefs] = a->nsite;
    l->ndefs++;
    a->nsite++;
}

static void ww_loc_add_use(WWAn *a, int local, int stmt, int node)
{
    WWLocal *l = &a->loc[local];

    if (l->nuses >= l->nuses_cap) {
        int ncap = l->nuses_cap ? l->nuses_cap * 2 : 8;

        l->use_stmt = (int *)realloc(l->use_stmt, ncap * sizeof(int));
        l->use_node = (int *)realloc(l->use_node, ncap * sizeof(int));
        if (!l->use_stmt || !l->use_node) {
            a->w->fail = 1;
            return;
        }
        l->nuses_cap = ncap;
    }
    l->use_stmt[l->nuses] = stmt;
    l->use_node[l->nuses] = node;
    l->nuses++;
}

static int ww_lowest_bit(unsigned m)
{
    int k = 0;

    while (!(m & 1u)) {
        k++;
        m >>= 1;
    }
    return k;
}

/* collect definitions from the statement cache; the use collection walks the
   cached trees - the "on-demand" AST pass, no separate IR is built */
static void wwx64_collect(WWAn *a)
{
    WWT *w = a->w;
    unsigned m;
    int i;

    /* prologue definitions attach to the entry label (statement 0) */
    for (m = w->arg_used; m; m &= m - 1)
        ww_loc_add_def(a, w->var_count + ww_lowest_bit(m), 0);
    for (m = w->cell_used; m; m &= m - 1)
        ww_loc_add_def(a, w->var_count + w->arg_count + ww_lowest_bit(m), 0);
    for (i = 0; i < w->ns; i++)
        if (w->stmts[i].op == WS_STORE)
            ww_loc_add_def(a, w->stmts[i].k, i);

    /* A local whose every definition is an exact int32 keeps its value in the
       int domain: the home slot holds an int32 and a read is one `mov`. The
       alternative - what this used to do - is to widen each definition to a
       double and narrow it again at every use, which for a loop counter that
       also feeds bitwise ops costs two conversions and a canary check per use.

       "Every" is the whole condition: one definition that is not int-flagged
       (a sum of doubles, a value from a call) and the slot must hold a double
       for all of them, since the reads cannot tell which definition they saw. */
    {
        int k;

        for (k = 0; k < a->nlocal; k++)
            a->loc_is_int[k] = 0;
        /* Off by default. Measured on `bitops`: keeping a loop-carried int in
           its frame slot cost 77ms against leaving it a double in a pool
           register (203 vs 126). The conversions are register-only; the slot
           is a load per use. The machinery stays so a shape that does win can
           turn it on, but nothing turns it on today. */
        if (0) {
            for (i = 0; i < w->ns; i++) {
                WStmt *s = &w->stmts[i];

                if (s->op != WS_STORE || s->k < 0 || s->k >= a->nlocal)
                    continue;
                /* A u32 definition disqualifies as well: the slot would hold
                   its int32 reading and every read would box that signed. */
                if (!w->nodes[s->a].is_int || w->nodes[s->a].is_u32) {
                    a->loc_is_int[s->k] = 2;    /* disqualified */
                } else if (a->loc_is_int[s->k] == 0) {
                    a->loc_is_int[s->k] = 1;
                }
            }
            for (k = 0; k < a->nlocal; k++)
                if (a->loc_is_int[k] == 2)
                    a->loc_is_int[k] = 0;
        }
    }

    /* The walk ran before the flag existed, so a bitwise use of such a local
       carries a WN_TOI32 wrapper it no longer needs - that wrapper is what
       emits the cvttsd2si/cvtsi2sd pair. Drop it where the consumer is a
       bitwise op, the only place it was added for. */
    for (i = 0; i < w->nn; i++) {
        WNode *n = &w->nodes[i];

        if (n->op == WN_LOC && n->aux >= 0 && n->aux < a->nlocal
            && a->loc_is_int[n->aux])
            n->is_int = 1;
    }
    for (i = 0; i < w->nn; i++) {
        WNode *n = &w->nodes[i];
        int side;

        if (n->op != WN_BIN || !(n->wb >= WB_AND && n->wb <= WB_SAR))
            continue;
        for (side = 0; side < 2; side++) {
            int child = side ? n->b : n->a;
            WNode *src;

            if (child < 0)
                continue;
            src = &w->nodes[child];
            if (src->op != WN_TOI32 || src->a < 0)
                continue;
            if (w->nodes[src->a].op != WN_LOC)
                continue;
            if (w->nodes[src->a].aux < 0 || w->nodes[src->a].aux >= a->nlocal
                || !a->loc_is_int[w->nodes[src->a].aux])
                continue;
            if (side)
                n->b = src->a;
            else
                n->a = src->a;
        }
    }
}

static int wwx64_node_local(WWAn *a, WNode *n)
{
    WWT *w = a->w;

    switch (n->op) {
    case WN_LOC:
        return n->aux;
    case WN_ARG:
        return w->var_count + n->aux;
    case WN_CREF:
        return w->var_count + w->arg_count + n->aux;
    default:
        return -1;
    }
}

static void wwx64_collect_uses_tree(WWAn *a, int stmt, int node)
{
    WWT *w = a->w;
    WNode *n = &w->nodes[node];
    int l = wwx64_node_local(a, n);

    if (l >= 0)
        ww_loc_add_use(a, l, stmt, node);
    if (n->a >= 0)
        wwx64_collect_uses_tree(a, stmt, n->a);
    if (n->b >= 0)
        wwx64_collect_uses_tree(a, stmt, n->b);
}

static void wwx64_collect_uses(WWAn *a)
{
    WWT *w = a->w;
    int i;

    for (i = 0; i < w->ns; i++) {
        WStmt *s = &w->stmts[i];

        if (s->op == WS_STORE || s->op == WS_RET || s->op == WS_MAT
            || s->op == WS_CONDBR)
            wwx64_collect_uses_tree(a, i, s->a);
    }
}

/* ---- reaching definitions: forward bitset fixpoint over the CFG ---- */

static void wwx64_reach(WWAn *a)
{
    WWT *w = a->w;
    int words = (a->nsite + 63) / 64;
    int n = a->nstmt;
    uint64_t *in = NULL, *out = NULL, *tmp = NULL;
    int *pred_n = NULL, *pred_a = NULL, **pred_l = NULL;
    int i, round, changed, w64;

    if (words <= 0 || a->nsite > 1024) {
        if (a->nsite > 1024)
            w->fail = 1;
        a->reach = NULL;
        return;
    }
    a->reach = (uint64_t *)calloc((size_t)n * words, sizeof(uint64_t));
    a->kill = (uint64_t *)calloc((size_t)n * words, sizeof(uint64_t));
    a->gen = (uint64_t *)calloc((size_t)n * words, sizeof(uint64_t));
    in = (uint64_t *)calloc((size_t)n * words, sizeof(uint64_t));
    out = (uint64_t *)calloc((size_t)n * words, sizeof(uint64_t));
    tmp = (uint64_t *)calloc((size_t)words, sizeof(uint64_t));
    pred_n = (int *)calloc((size_t)n, sizeof(int));
    pred_a = (int *)calloc((size_t)n, sizeof(int));
    pred_l = (int **)calloc((size_t)n, sizeof(int *));
    if (!a->reach || !a->kill || !a->gen || !in || !out || !tmp
        || !pred_n || !pred_a || !pred_l) {
        w->fail = 1;
        goto done;
    }
    /* gen/kill per statement, built from the site tables: several
       prologue sites share statement 0, so iterate sites, not statements */
    for (i = 0; i < a->nsite; i++) {
        int st = a->site_loc[i];
        int l = a->site_local[i];
        int j;

        if (st < 0 || st >= n || l < 0)
            continue;
        a->gen[st * words + (i >> 6)] |= (uint64_t)1 << (i & 63);
        for (j = 0; j < a->loc[l].ndefs; j++) {
            int s2 = a->loc[l].def_site[j];

            if (s2 != i)
                a->kill[st * words + (s2 >> 6)] |= (uint64_t)1 << (s2 & 63);
        }
    }
    /* predecessor lists: branch targets + fall-through */
    for (i = 0; i < n; i++) {
        WStmt *s = &w->stmts[i];
        int add_to[2], nadd = 0, q;

        if (s->op == WS_BR || s->op == WS_CONDBR) {
            int t = w->pos2stmt[s->tgt];

            if (t >= 0)
                add_to[nadd++] = t;
        }
        if (s->op != WS_BR && s->op != WS_RET && s->op != WS_DEOPT
            && i + 1 < n)
            add_to[nadd++] = i + 1;
        for (q = 0; q < nadd; q++) {
            int t = add_to[q];

            if (pred_n[t] == pred_a[t]) {
                int ncap = pred_a[t] ? pred_a[t] * 2 : 4;
                int *nl = (int *)realloc(pred_l[t], ncap * sizeof(int));

                if (!nl) {
                    w->fail = 1;
                    goto done;
                }
                pred_l[t] = nl;
                pred_a[t] = ncap;
            }
            pred_l[t][pred_n[t]++] = i;
        }
    }
    for (round = 0; round < n + 2; round++) {
        changed = 0;
        for (i = 0; i < n; i++) {
            int p;

            memset(tmp, 0, (size_t)words * sizeof(uint64_t));
            for (p = 0; p < pred_n[i]; p++) {
                int src = pred_l[i][p];

                for (w64 = 0; w64 < words; w64++)
                    tmp[w64] |= out[src * words + w64];
            }
            for (w64 = 0; w64 < words; w64++) {
                uint64_t n_in = tmp[w64];
                uint64_t n_out = (n_in & ~a->kill[i * words + w64])
                    | a->gen[i * words + w64];

                if (in[i * words + w64] != n_in
                    || out[i * words + w64] != n_out)
                    changed = 1;
                in[i * words + w64] = n_in;
                out[i * words + w64] = n_out;
            }
        }
        if (!changed)
            break;
    }
    /* copy in[] into a->reach (the reaching set BEFORE each statement) */
    memcpy(a->reach, in, (size_t)n * words * sizeof(uint64_t));
    if (wwx64_dbg_env("WHALE_WWX64_DBG")) {
        for (i = 0; i < n; i++) {
            int w2;

            fprintf(stderr, "[wwx64] reach in[%d] op=%d =", i,
                    w->stmts[i].op);
            for (w2 = words - 1; w2 >= 0; w2--)
                fprintf(stderr, " %016llx",
                        (unsigned long long)a->reach[i * words + w2]);
            fprintf(stderr, "\n");
        }
    }
done:
    free(in);
    free(out);
    free(tmp);
    for (i = 0; i < n; i++)
        free(pred_l[i]);
    free(pred_n);
    free(pred_a);
    free(pred_l);
}



/* ---- ranges, phi unification, and the linear scan ----
 *
 * One range per definition site: [def stmt, last use before the next def].
 * A use whose reaching-definition set holds more than one site (a loop head,
 * a loop exit, an if/else join) unions the ranges of all its reaching
 * definitions: they share one register, which is what lets a loop-carried
 * local ride in xmm across the back edge with no store/reload per iteration.
 * Groups are allocated whole by extended linear scan; a group that does not
 * fit degrades to its frame slot for its whole extent, which is always
 * correct. */

#define WW_POOL_REGS 8           /* xmm6..xmm13 */
#define WW_POOL_FIRST 6

static int ww_group_cmp(const void *pa, const void *pb)
{
    const WWGroup *a = (const WWGroup *)pa, *b = (const WWGroup *)pb;

    return a->lo - b->lo;
}

static int ww_uf_find(int *parent, int i)
{
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

static void ww_uf_union(int *parent, int a, int b)
{
    a = ww_uf_find(parent, a);
    b = ww_uf_find(parent, b);
    if (a != b)
        parent[a] = b;
}

static int wwx64_allocate(WWAn *a)
{
    WWT *w = a->w;
    int words = (a->nsite + 63) / 64;
    int nrange = a->nsite;
    WWRange *ranges = NULL;
    int *parent = NULL, *root_to_group = NULL, *use_root = NULL;
    WWGroup *groups = NULL;
    int ngroup = 0;
    int i, j, k, ok = 1;

    if (nrange == 0)
        return 1;               /* no definitions: every read is memory */
    ranges = (WWRange *)calloc((size_t)nrange, sizeof(WWRange));
    parent = (int *)malloc((size_t)nrange * sizeof(int));
    root_to_group = (int *)malloc((size_t)nrange * sizeof(int));
    use_root = (int *)malloc((size_t)(w->nn + 1) * sizeof(int));
    if (!ranges || !parent || !root_to_group || !use_root) {
        ok = 0;
        goto out;
    }
    for (i = 0; i < w->nn; i++)
        use_root[i] = -1;
    for (i = 0; i < nrange; i++)
        root_to_group[i] = -1;

    /* pass 1: one range per definition site. Def sites double as range ids:
       the ranges were built in site order, so range[s] is site s's range. */
    {
        int site = 0;

        for (k = 0; k < a->nlocal; k++) {
            WWLocal *l = &a->loc[k];

            for (j = 0; j < l->ndefs; j++, site++) {
                int p = l->def_stmt[j];
                int q = (j + 1 < l->ndefs) ? l->def_stmt[j + 1] : a->nstmt;
                int hi = p, u;

                for (u = 0; u < l->nuses; u++) {
                    int us = l->use_stmt[u];

                    if (us >= p && us < q && us > hi)
                        hi = us;
                }
                ranges[site].lo = p;
                ranges[site].hi = hi;
                ranges[site].local = k;
                parent[site] = site;
            }
        }
    }

    /* pass 2: per use, reaching definitions; two or more sites union their
       ranges - that is the phi resolution */
    for (k = 0; k < a->nlocal && ok; k++) {
        WWLocal *l = &a->loc[k];

        /* The reaching-definition set is a uint64_t, so a local with more than
           31 definitions cannot be resolved. Skipping it here was wrong: the
           local still got a register group, so its reads loaded whatever the
           group happened to hold - a 31-statement accumulator returned NaN
           while the interpreter returned the right answer. Refuse the whole
           function instead; the generator then emits it as before. */
        if (l->ndefs > 31) {
            ok = 0;
            goto out;
        }
        for (i = 0; i < l->nuses; i++) {
            int us = l->use_stmt[i];
            int nsites = 0, first = -1;

            for (j = 0; j < l->ndefs; j++) {
                int site = l->def_site[j];

                if (a->reach[us * words + (site >> 6)]
                    & ((uint64_t)1 << (site & 63))) {
                    nsites++;
                    if (first < 0)
                        first = site;
                    else
                        ww_uf_union(parent, first, site);
                }
            }
            if (wwx64_dbg_env("WHALE_WWX64_DBG"))
                fprintf(stderr, "[wwx64] use local=%d stmt=%d nsites=%d\n",
                        k, us, nsites);
            if (first >= 0)
                use_root[l->use_node[i]] = ww_uf_find(parent, first);
            /* nsites == 0: never assigned on some path - the read comes from
               the NaN-initialised home slot, which is what QuickJS's own
               frame initialisation would have produced */
        }
    }

    /* pass 3: groups from union-find roots; spans cover member ranges and
       every use mapped into the group */
    for (i = 0; i < nrange && ok; i++) {
        int root = ww_uf_find(parent, i);
        int g = root_to_group[root];

        if (g < 0) {
            WWGroup *ng;

            g = ngroup++;
            ng = (WWGroup *)realloc(groups, (size_t)ngroup * sizeof(WWGroup));
            if (!ng) {
                ok = 0;
                goto out;
            }
            groups = ng;
            root_to_group[root] = g;
            groups[g].lo = ranges[i].lo;
            groups[g].hi = ranges[i].hi;
            groups[g].reg = -1;
            groups[g].local = ranges[i].local;
            groups[g].id = g;
        } else {
            if (ranges[i].lo < groups[g].lo)
                groups[g].lo = ranges[i].lo;
            if (ranges[i].hi > groups[g].hi)
                groups[g].hi = ranges[i].hi;
        }
    }
    for (k = 0; k < a->nlocal && ok; k++) {
        WWLocal *l = &a->loc[k];

        for (i = 0; i < l->nuses; i++) {
            int root = use_root[l->use_node[i]];

            if (root >= 0) {
                int g = root_to_group[root];

                a->node_group[l->use_node[i]] = g;
                if (l->use_stmt[i] < groups[g].lo)
                    groups[g].lo = l->use_stmt[i];
                if (l->use_stmt[i] > groups[g].hi)
                    groups[g].hi = l->use_stmt[i];
            }
        }
    }
    for (i = 0; i < a->nstmt && ok; i++) {
        a->store_group[i] = -1;
        if (w->stmts[i].op == WS_STORE) {
            WWLocal *l = &a->loc[w->stmts[i].k];
            int jj;

            for (jj = 0; jj < l->ndefs; jj++) {
                if (l->def_stmt[jj] == i) {
                    a->store_group[i] =
                        root_to_group[ww_uf_find(parent, l->def_site[jj])];
                    break;
                }
            }
        }
    }

    /* pass 4: extended linear scan over the groups. Active = spans covering
       the current position; eviction takes the furthest end and degrades
       that group to memory for its whole extent. */
    qsort(groups, (size_t)ngroup, sizeof(WWGroup), ww_group_cmp);
    {
        int *active = (int *)malloc((size_t)(ngroup + 1) * sizeof(int));
        int nactive = 0;
        int last_hi[1024];

        if (!active || a->nlocal > 1024) {
            ok = 0;
            free(active);
            goto out;
        }
        for (k = 0; k < a->nlocal; k++)
            last_hi[k] = -1;
        for (i = 0; i < ngroup; i++) {
            unsigned occupied = 0, freem;
            int r, victim = -1, vi = -1;

            for (j = 0; j < nactive; j++) {
                if (groups[active[j]].hi < groups[i].lo) {
                    active[j] = active[nactive - 1];
                    nactive--;
                    j--;
                }
            }
            /* An int-resident local cannot live in the pool: those registers
               hold doubles, and the whole point of the flag is that the value
               never becomes a double. Leave it in its frame slot. */
            if (a->loc_is_int[groups[i].local]) {
                groups[i].reg = -1;
                continue;
            }
            for (j = 0; j < nactive; j++) {
                int bit = groups[active[j]].reg - WW_POOL_FIRST;

                if (bit >= 0 && bit < WW_POOL_REGS)
                    occupied |= 1u << bit;
            }
            /* A group of a local overlapping another group of that same local
               must not land in the SAME register - but `occupied` already
               excludes every active group's register, same local or not, so
               that is guaranteed by the allocation below. Spilling here was
               unconditional, so `bitops` sent two groups of `acc`/`bits` to
               their frame slots while six pool registers sat free, which is
               what put 32 of its 40 `movsd`s on the stack.

               Keeping last_hi per local is still needed: a later group of the
               same local must not be picked as an eviction victim when the
               register is scarce. */
            last_hi[groups[i].local] = groups[i].hi;
            last_hi[groups[i].local] = groups[i].hi;
            if (wwx64_dbg_env("WHALE_WWX64_DBG"))
                fprintf(stderr, "[wwx64] scan grp lo=%d hi=%d local=%d "
                                "occupied=%x freem=%x\n",
                        groups[i].lo, groups[i].hi, groups[i].local,
                        occupied, ((1u << WW_POOL_REGS) - 1) & ~occupied & 0xFF);
            freem = ((1u << WW_POOL_REGS) - 1) & ~occupied & 0xFF;
            if (freem) {
                for (r = 0; r < WW_POOL_REGS; r++)
                    if (freem & (1u << r))
                        break;
                groups[i].reg = WW_POOL_FIRST + r;
                a->xmm_used_mask |= 1u << (groups[i].reg - WW_POOL_FIRST);
            } else {
                for (j = 0; j < nactive; j++)
                    if (vi < 0 || groups[active[j]].hi > groups[victim].hi) {
                        victim = active[j];
                        vi = j;
                    }
                groups[i].reg = groups[victim].reg;
                groups[victim].reg = -1;
                a->spilled_groups++;
                active[vi] = i;
                continue;
            }
            active[nactive++] = i;
        }
        free(active);
    }

    /* publish register decisions. store_group[]/node_group[] hold indices
       into the PRE-SORT groups array; the scan above reordered it, so the
       register travels by the group's stable id, not its slot. */
    {
        int *reg_by_id = (int *)malloc((size_t)ngroup * sizeof(int));

        if (!reg_by_id) {
            ok = 0;
            goto out;
        }
        for (i = 0; i < ngroup; i++)
            reg_by_id[groups[i].id] = groups[i].reg;
        for (k = 0; k < a->nlocal; k++) {
            WWLocal *l = &a->loc[k];

            for (i = 0; i < l->nuses; i++) {
                int g = a->node_group[l->use_node[i]];

                a->node_reg[l->use_node[i]] = (g >= 0) ? reg_by_id[g] : -1;
            }
        }
        for (i = 0; i < a->nstmt; i++) {
            int g = a->store_group[i];

            a->store_group[i] = (g >= 0) ? reg_by_id[g] : -1;
        }
        free(reg_by_id);
    }

out:
    free(ranges);
    free(parent);
    free(root_to_group);
    free(use_root);
    free(groups);
    return ok && !w->fail;
}

/* ======================================================================
 * 5. machine-code emission
 * ==================================================================== */

struct WWFrame {
    int total;              /* bytes subtracted from rsp; 8 mod 16 so the
                               body keeps rsp 16-aligned for its own calls */
    int off_ctx, off_args, off_deopt, off_varrefs;
    int off_scdeopt;
    int off_cells;          /* 4 * 8: JS_WhaleVarRefPval results */
    int off_mod_a, off_mod_b, off_toi;
    int off_poolsave;       /* SysV: the ELS pool across the cold calls */
    int off_locals;         /* var_count doubles */
    int off_stack;          /* stack_size doubles (materialised temps) */
    int off_calls;          /* self-call argument areas */
    int off_spill;          /* binop call-spill slots */
    int off_xmm;            /* 16-aligned callee-saved xmm save area */
    int off_r12, off_r13;
    int xmm_used;           /* bitmask over the 8 pool slots */
    int n_spill, n_callargs;
};
typedef struct WWFrame WWFrame;


typedef struct {
    WWAn *an;
    WWT *w;
    WWC *c;
    WWFrame *fr;
    unsigned xmm_free;      /* bit k = xmmk free, k in 0..5 */
    unsigned gpr_free;      /* bit k = the k-th of rcx,rdx,r8,r9,r10,r11 */
    int *label_code;        /* per statement: code offset of its label */
    int epilogue_stmt;      /* synthetic statement: the shared exit */
    int deopt_stmt;         /* synthetic statement: *deopt = 1; return 0 */
    int n_toi;              /* any ToInt32 emitted? (canary needed) */
    int stmt_i;
} WWEmit;

static const int wwx64_gpr_pool[6] = { X_RCX, X_RDX, X_R8, X_R9, X_R10, X_R11 };

static int em_xmm_alloc(WWEmit *e)
{
    int r;

    for (r = 0; r < 6; r++)
        if (e->xmm_free & (1u << r)) {
            e->xmm_free &= ~(1u << r);
            return r;
        }
    return -1;
}

static void em_xmm_free(WWEmit *e, int r)
{
    if (r >= 0)
        e->xmm_free |= 1u << r;
}

static int em_gpr_alloc(WWEmit *e)
{
    int k;

    for (k = 0; k < 6; k++)
        if (e->gpr_free & (1u << k)) {
            e->gpr_free &= ~(1u << k);
            return wwx64_gpr_pool[k];
        }
    return -1;
}

static void em_gpr_free(WWEmit *e, int gpr)
{
    int k;

    for (k = 0; k < 6; k++)
        if (wwx64_gpr_pool[k] == gpr) {
            e->gpr_free |= 1u << k;
            return;
        }
}

/* lea r64, [rsp+d] */
static int ww_lea_rsp(WWC *c, int gpr, int32_t disp)
{
    if (!ww_b(c, (uint8_t)ww_rex(1, gpr >= 8, 0, 0)))
        return 0;
    if (!ww_b(c, 0x8D))
        return 0;
    if (disp >= -128 && disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x40 | ((gpr & 7) << 3) | 0x04)))
            return 0;
        if (!ww_b(c, 0x24))
            return 0;
        return ww_b(c, (uint8_t)disp);
    }
    if (!ww_b(c, (uint8_t)(0x80 | ((gpr & 7) << 3) | 0x04)))
        return 0;
    if (!ww_b(c, 0x24))
        return 0;
    return ww_d32(c, disp);
}

/* movsd xmm <-> [gpr + disp8] (store = 1); the closure-cell reads */
/* movsd xmm <-> [gpr + disp8] (store = 1); the closure-cell reads */
static int ww_movsd_gpr(WWC *c, int xmm, int gpr, int8_t disp, int store)
{
    int op = store ? 0x11 : 0x10;

    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(0, xmm >= 8, 0, gpr >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    if (!ww_b(c, (uint8_t)(0x40 | ((xmm & 7) << 3) | (gpr & 7))))
        return 0;
    return ww_b(c, (uint8_t)disp);
}

/* cvtsi2sd xmm, dword [gpr] - the int32 payload of a closure cell */
/* cvtsi2sd xmm, dword [gpr] - the int32 payload of a closure cell */
static int ww_cvtsi2sd_gpr(WWC *c, int xmm, int gpr)
{
    if (!ww_b(c, 0xF2))
        return 0;
    if (!ww_b(c, (uint8_t)ww_rex(0, xmm >= 8, 0, gpr >= 8)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, 0x2A))
        return 0;
    return ww_b(c, (uint8_t)(0x00 | ((xmm & 7) << 3) | (gpr & 7)));
}

/* mov r64, imm64 + call r/m64: helpers are few and cold; no pointer table,
   no relocation - the address is baked at build time */
static int ww_call_abs(WWC *c, void *fn)
{
    if (!ww_mov_r64_imm64(c, X_RAX, (uint64_t)(uintptr_t)fn))
        return 0;
    if (!ww_b(c, 0xFF))
        return 0;
    return ww_b(c, (uint8_t)(0xD0 | (X_RAX & 7)));      /* call rax */
}

/* SysV: every xmm is caller-saved, so the ELS pool must survive the two
   mid-body cold calls. Spill the whole used pool to the frame and bring it
   back - the calls are cold, the eight movsd pairs never run hot. */
static int ww_pool_save(WWEmit *e)
{
#if WWABI_WIN
    (void)e;
    return 1;
#else
    WWC *c = e->c;
    int i;

    for (i = 0; i < WW_POOL_REGS; i++)
        if (e->fr->xmm_used & (1u << i))
            if (!ww_movsd_rsp(c, WW_POOL_FIRST + i,
                              e->fr->off_poolsave + i * 8, 1))
                return 0;
    return 1;
#endif
}

static int ww_pool_restore(WWEmit *e)
{
#if WWABI_WIN
    (void)e;
    return 1;
#else
    WWC *c = e->c;
    int i;

    for (i = WW_POOL_REGS - 1; i >= 0; i--)
        if (e->fr->xmm_used & (1u << i))
            if (!ww_movsd_rsp(c, WW_POOL_FIRST + i,
                              e->fr->off_poolsave + i * 8, 0))
                return 0;
    return 1;
#endif
}

/* spec ToInt32: cvttsd2si into rax, the INT64_MIN canary in r12, and the
   engine's JS_WhaleToInt32 when the conversion overflowed.

   Two things about the hot path matter more than they look.

   The guard compares the FULL 64 bits. A 32-bit `cmp` looked at only the low
   half of the canary, so any result whose low 32 bits were zero - ToInt32(0),
   `i & 0`, any multiple of 2^32 - compared equal to INT64_MIN and took the
   cold path. Correct, but the cold path is a call, and a loop doing
   ToInt32(0) ran 199 ms against TCC's 53 ms because of it.

   The slow path is out of line. Inline it is a `movsd`, a 10-byte `movabs`
   and a `call` in the middle of the loop, decoded on every trip and executed
   never. The block is emitted once after the epilogue and reached with a
   5-byte `call`, so the loop is `cvttsd2si` / `cmp` / `jne` plus one call
   instruction that is not taken.

   The store to the frame is only needed for the cold path, and the cold path
   reloads *after* pushing its own frame. So the value is written once, here,
   from the register the caller already has - and not copied to xmm0 first
   (which was one instruction per trip for nothing). */
static int em_toi32(WWEmit *e, int xmm_val)
{
    WWC *c = e->c;

    e->n_toi = 1;
    /* The cold path needs the original double, and it is shared by every
       site, so it always reloads from the frame. A callee-saved source
       (xmm6-13) could be read in place, but then the block would have to be
       per site - which puts the cold code back inside the loop. One 5-byte
       store per trip is the right trade against that. */
    if (!ww_movsd_rsp(c, xmm_val, e->fr->off_toi, 1))
        return -1;
    if (!ww_cvttsd2si64(c, X_RAX, xmm_val))
        return -1;
    if (!ww_b(c, 0x4C) || !ww_b(c, 0x39) || !ww_b(c, 0xE0))  /* cmp rax, r12 */
        return -1;
    /* `jne` skips over a `call cold` that only runs on overflow (equal to the
       canary); the call is 5 bytes and never taken in practice. */
    if (!ww_b(c, (uint8_t)(0x70 | CC_NE)) || !ww_b(c, 5))
        return -1;
    if (c->toi_fix_n >= c->toi_fix_cap) {
        int ncap = c->toi_fix_cap ? c->toi_fix_cap * 2 : 8;
        int *nf = (int *)realloc(c->toi_fix, (size_t)ncap * sizeof(int));

        if (!nf)
            return -1;
        c->toi_fix = nf;
        c->toi_fix_cap = ncap;
    }
    if (!ww_b(c, 0xE8))                     /* call the shared cold block */
        return -1;
    c->toi_fix[c->toi_fix_n++] = (int)c->b.len;
    if (!ww_d32(c, 0))
        return -1;
    c->toi_used = 1;
    return X_RAX;                                       /* result in eax */
}

/* The shared ToInt32 slow path, emitted once after the epilogue.

   Reached with a `call`, which leaves rsp 8 below where the body had it (the
   body keeps rsp 16-aligned, so after the call it is 8 mod 16). One more
   `sub $8` restores alignment for the helper's own call - the sub must be
   8 mod 16, so `sub 8` (not 40) is the value that works. Frame slots are then
   16 bytes further away than in the body, not 8+40.

   The helper is reached with a 10-byte `movabs` + `call`: 12 bytes of cold
   code here instead of 12 bytes decoded on every trip of the loop. */
static int ww_emit_toi_cold(WWEmit *e)
{
    WWC *c = e->c;
    int i;

    if (!c->toi_used)
        return 1;
    for (i = 0; i < c->toi_fix_n; i++) {
        int64_t rel = (int64_t)c->b.len - (int64_t)(c->toi_fix[i] + 4);

        if (rel < INT32_MIN || rel > INT32_MAX)
            return 0;
        memcpy(c->b.buf + c->toi_fix[i], &rel, 4);
    }
    /* sub $8, %rsp - restores the 16-byte alignment the helper's call needs */
    if (!ww_b(c, 0x48) || !ww_b(c, 0x83) || !ww_b(c, 0xEC) || !ww_b(c, 8))
        return 0;
    /* movsd [rsp+16+off_toi], %xmm0: the call pushed 8, the sub took 8 */
    if (!ww_movsd_rsp(c, 0, e->fr->off_toi + 16, 0))
        return 0;
    if (!ww_pool_save(e))
        return 0;
    if (!ww_call_abs(c, (void *)JS_WhaleToInt32))
        return 0;
    if (!ww_pool_restore(e))
        return 0;
    if (!ww_b(c, 0x48) || !ww_b(c, 0x83) || !ww_b(c, 0xC4) || !ww_b(c, 8))
        return 0;
    return ww_b(c, 0xC3);
}

/* forward local jumps inside one emitted construct: record the rel32 site,
   patch when the target's offset is known */
typedef struct {
    size_t site;
    int label;              /* 0 = slow path, 1 = done */
} WLocalFix;

static int ww_lfix_add(WLocalFix *fixes, int *n, size_t site, int label)
{
    if (*n >= 16)
        return 0;
    fixes[*n].site = site;
    fixes[*n].label = label;
    (*n)++;
    return 1;
}

static void ww_lfix_patch(WLocalFix *fixes, int n, WWC *c,
                          size_t slow_at, size_t done_at)
{
    int i;

    for (i = 0; i < n; i++) {
        size_t target = fixes[i].label ? done_at : slow_at;
        int32_t rel = (int32_t)((int64_t)target - (int64_t)(fixes[i].site + 4));

        memcpy(c->b.buf + fixes[i].site, &rel, 4);
    }
}

/* ---- the domain-crossing conversions ---- */

/* spec ToInt32: cvttsd2si into rax, the INT64_MIN canary in r12, and the
   engine's JS_WhaleToInt32 when the conversion overflowed (NaN -> 0, the
   infinities, modulo semantics for |x| >= 2^63).

   Two things about the hot path matter more than they look.

   The guard compares the FULL 64 bits. A 32-bit `cmp` looked at only the low
   half of the canary, so any result whose low 32 bits were zero - ToInt32(0),
   `i & 0`, any multiple of 2^32 - compared equal to INT64_MIN and took the
   cold path. Correct, but the cold path is a call, and a loop doing
   ToInt32(0) ran 199 ms against TCC's 53 ms because of it.

   The slow path is out of line: emitted once after the epilogue and reached
   with a 5-byte `call`. Inline it is a `movsd`, a 10-byte `movabs` and a
   `call` sitting in the middle of the loop, decoded on every trip and
   executed never.

   The value is stored to the frame for the cold path but converted straight
   from the source register - copying it to xmm0 first was one instruction
   per trip for nothing. */

static int em_dbl(WWEmit *e, int node);
static int em_int(WWEmit *e, int node);

/* Like em_dbl, but allowed to hand back a register the caller must NOT free.

   A local that already lives in a pool register needs no copy to be *read*:
   `i < n` can compare the group's own register against the loaded n directly.
   em_dbl always allocates a scratch and copies into it - that is what lets
   every caller free its result unconditionally - and in a loop test that copy
   is one instruction on every trip, visible in the disassembly as
   `vmovsd %xmm8,%xmm8,%xmm0` immediately before the `ucomisd`.

   Sets *owned: 1 means the caller frees it, 0 means it is the group's own
   register and must be left alone. */
static int em_dbl_ro(WWEmit *e, int node, int *owned)
{
    WNode *n = &e->w->nodes[node];

    *owned = 1;
    if (n->op == WN_LOC) {
        int reg = e->an->node_reg[node];

        if (reg >= WW_POOL_FIRST && reg < WW_POOL_FIRST + WW_POOL_REGS) {
            *owned = 0;
            return reg;
        }
    }
    return em_dbl(e, node);
}

/* the self-call: evaluate arguments into the frame area, reset the deopt
   flag, call this very core (rel32, patched after commit), check the flag */
static int em_selfcall(WWEmit *e, int node)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    int argc = n->aux;
    int i, area = n->spill_off;

    for (i = 0; i < argc; i++) {
        int rx = em_dbl(e, w->call_args[n->ival + i]);

        if (rx < 0)
            return -1;
        if (!ww_movsd_rsp(c, rx, area + i * 8, 1)) {
            em_xmm_free(e, rx);
            return -1;
        }
        em_xmm_free(e, rx);
    }
    /* mov dword [rsp+scdeopt], 0 */
    if (!ww_b(c, 0xC7) || !ww_b(c, 0x44) || !ww_b(c, 0x24)
        || !ww_b(c, (uint8_t)e->fr->off_scdeopt) || !ww_d32(c, 0))
        return -1;
    if (!ww_mov64_rsp(c, WW_PREG_CTX, e->fr->off_ctx, 0)
        || !ww_mov64_rsp(c, WW_PREG_ARGS, e->fr->off_args, 0)
        || !ww_lea_rsp(c, WW_PREG_AN, area)
        || !ww_lea_rsp(c, WW_PREG_DEOPT, e->fr->off_scdeopt))
        return -1;
#if WWABI_WIN
    /* stack args: ret_obj = NULL at [rsp+0x20], var_refs at [rsp+0x28] */
    if (!ww_b(c, 0x48) || !ww_b(c, 0xC7) || !ww_b(c, 0x44)
        || !ww_b(c, 0x24) || !ww_b(c, 0x20) || !ww_d32(c, 0))
        return -1;
    if (!ww_mov64_rsp(c, X_RAX, e->fr->off_varrefs, 0)
        || !ww_mov64_rsp(c, X_RAX, 0x28, 1))
        return -1;
#else
    if (!ww_mov_r32_imm(c, X_R8, 0)
        || !ww_mov64_rsp(c, WW_PREG_VREFS, e->fr->off_varrefs, 0))
        return -1;
#endif
    if (!ww_call_rel32(c, -1))
        return -1;
    /* cmp dword [rsp+scdeopt], 0; jne deopt */
    if (!ww_b(c, 0x83) || !ww_b(c, 0x7C) || !ww_b(c, 0x24)
        || !ww_b(c, (uint8_t)e->fr->off_scdeopt) || !ww_b(c, 0))
        return -1;
    if (!ww_jcc_label(c, CC_NE, e->deopt_stmt))
        return -1;
    e->xmm_free &= ~(1u << 0);          /* xmm0 holds the result */
    return 0;
}

/* comparison as a value: 0/1 into a gpr (int domain). JS float compares are
   false on unordered - the operand order and the ja/jae family encode that
   without a parity branch on every site. */
static int em_cmp_gpr(WWEmit *e, int node)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    int ra, rb, spilled = 0;
    int g, g2 = -1, cc_a, cc_b = -1, need_and = 0, need_or = 0, swap;

    g = em_gpr_alloc(e);
    if (g < 0)
        return -1;
    ra = em_dbl(e, n->a);
    if (ra < 0) {
        em_gpr_free(e, g);
        return -1;
    }
    if (w->nodes[n->b].has_call) {
        if (!ww_movsd_rsp(c, ra, n->spill_off, 1)) {
            em_xmm_free(e, ra);
            em_gpr_free(e, g);
            return -1;
        }
        em_xmm_free(e, ra);
        spilled = 1;
    }
    rb = em_dbl(e, n->b);
    if (rb < 0) {
        em_xmm_free(e, ra);
        em_gpr_free(e, g);
        return -1;
    }
    if (spilled) {
        ra = em_xmm_alloc(e);
        if (ra < 0 || !ww_movsd_rsp(c, ra, n->spill_off, 0))
            return -1;
    }
    switch (n->wb) {
    case WB_LT: cc_a = CC_A;  cc_b = -1;  swap = 1; break;
    case WB_LE: cc_a = CC_AE; cc_b = -1;  swap = 1; break;
    case WB_GT: cc_a = CC_A;  cc_b = -1;  swap = 0; break;
    case WB_GE: cc_a = CC_AE; cc_b = -1;  swap = 0; break;
    case WB_EQ: cc_a = CC_E;  cc_b = CC_NP; need_and = 1; swap = 0; break;
    default:    cc_a = CC_NE; cc_b = CC_P;  need_or = 1;  swap = 0; break;
    }
    if (!ww_ucomis(c, swap ? rb : ra, swap ? ra : rb))
        return -1;
    if (!ww_setcc(c, cc_a, g))
        return -1;
    if (need_and || need_or) {
        g2 = em_gpr_alloc(e);
        if (g2 < 0)
            return -1;
        if (!ww_setcc(c, cc_b, g2))
            return -1;
        if (need_and ? !ww_alu_rr(c, 0x21, g, g2)
                     : !ww_alu_rr(c, 0x09, g, g2))
            return -1;
        em_gpr_free(e, g2);
    }
    if (!ww_movzx_r32_r8(c, g, g))
        return -1;
    em_xmm_free(e, ra);
    em_xmm_free(e, rb);
    return g;
}

/* `a % b` with the C path's exact guard: both operands strictly positive,
   <= INT32_MAX and integral take int idiv; everything else calls fmod
   (which owns -0, NaN and the infinities) */
static int em_mod(WWEmit *e, int node)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    WLocalFix fixes[16];
    int nfix = 0;
    int ra, rb, r0, r1, r2, rr;
    size_t slow_at, done_at;

    ra = em_dbl(e, n->a);
    if (ra < 0)
        return -1;
    if (!ww_movsd_rsp(c, ra, e->fr->off_mod_a, 1))
        return -1;
    em_xmm_free(e, ra);
    rb = em_dbl(e, n->b);
    if (rb < 0)
        return -1;
    if (!ww_movsd_rsp(c, rb, e->fr->off_mod_b, 1))
        return -1;
    em_xmm_free(e, rb);

    r0 = em_xmm_alloc(e);
    r1 = em_xmm_alloc(e);
    r2 = em_xmm_alloc(e);
    if (r0 < 0 || r1 < 0 || r2 < 0)
        return -1;
    if (!ww_load_const_d(c, r0, 0.0)
        || !ww_load_const_d(c, r2, 2147483647.0))
        return -1;

#define WW_MOD_GUARD(load_from, cc1, cc2)                              \
    do {                                                               \
        if (!ww_movsd_rsp(c, r1, (load_from), 0)                       \
            || !ww_ucomis(c, r1, (cc1) == CC_BE ? r0 : r2)             \
            || !ww_b(c, (uint8_t)(0x70 | (cc1)))                       \
            || !ww_b(c, (uint8_t)(cc2)))                               \
            return -1;                                                 \
    } while (0)
    (void)rr;
    /* guards jump to the slow path with rel32; sites recorded, patched at
       the end - no hand-counted displacements */
    ww_movsd_rsp(c, r1, e->fr->off_mod_a, 0);
    ww_ucomis(c, r1, r0);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_BE)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    ww_movsd_rsp(c, r1, e->fr->off_mod_b, 0);
    ww_ucomis(c, r1, r0);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_BE)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    ww_movsd_rsp(c, r1, e->fr->off_mod_a, 0);
    ww_ucomis(c, r1, r2);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_A)))               /* ja rel32 */
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    ww_movsd_rsp(c, r1, e->fr->off_mod_b, 0);
    ww_ucomis(c, r1, r2);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_A)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    /* integrality: cvttsd2si, convert back, compare (unordered -> slow) */
    ww_movsd_rsp(c, r1, e->fr->off_mod_a, 0);
    ww_cvttsd2si32(c, X_RAX, r1);
    ww_cvtsi2sd_rr(c, r1, X_RAX);
    ww_movsd_rsp(c, r2, e->fr->off_mod_a, 0);
    ww_ucomis(c, r2, r1);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_P)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_NE)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    ww_movsd_rsp(c, r1, e->fr->off_mod_b, 0);
    ww_cvttsd2si32(c, X_RAX, r1);
    ww_cvtsi2sd_rr(c, r1, X_RAX);
    ww_movsd_rsp(c, r2, e->fr->off_mod_b, 0);
    ww_ucomis(c, r2, r1);
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_P)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)(0x80 | CC_NE)))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 0) || !ww_d32(c, 0))
        return -1;
    /* idiv: eax = a, ecx = b, remainder in edx -> double */
    ww_movsd_rsp(c, r1, e->fr->off_mod_a, 0);
    ww_cvttsd2si32(c, X_RAX, r1);
    ww_movsd_rsp(c, r1, e->fr->off_mod_b, 0);
    ww_cvttsd2si32(c, X_RCX, r1);
    ww_xor_rr32(c, X_RDX, X_RDX);
    ww_idiv_r32(c, X_RCX);
    ww_cvtsi2sd_rr(c, 0, X_RDX);
    /* jmp done */
    if (!ww_b(c, 0xE9))
        return -1;
    if (!ww_lfix_add(fixes, &nfix, c->b.len, 1) || !ww_d32(c, 0))
        return -1;
    /* slow: fmod(a, b) -> xmm0 */
    slow_at = c->b.len;
    if (!ww_movsd_rsp(c, 0, e->fr->off_mod_a, 0)
        || !ww_movsd_rsp(c, 1, e->fr->off_mod_b, 0)
        || !ww_pool_save(e)
        || !ww_call_abs(c, (void *)fmod)
        || !ww_pool_restore(e))
        return -1;
    done_at = c->b.len;
    ww_lfix_patch(fixes, nfix, c, slow_at, done_at);
    (void)n;
    return 0;                   /* xmm0 holds the result */
#undef WW_MOD_GUARD
}

/* Does a call need the value in `reg` spilled to the frame before it?

   Only if `reg` is volatile across calls. On Windows x64 every pool register
   (xmm6-xmm15) is callee-saved, so a call cannot touch it and the spill is
   pure waste - it shows up in the disassembly as a `movsd` out and a `movsd`
   back around the ToInt32 cold path, per loop trip. The scratch registers
   xmm0-xmm5 are volatile and do need it. On SysV the whole pool is volatile,
   which is what ww_pool_save exists for. */
static int ww_needs_spill(int reg)
{
#if WWABI_WIN
    return reg < WW_POOL_FIRST;
#else
    return 1;
#endif
}

/* A right operand that is a compile-time double, so the binop can encode it as
   a pool memory operand. Integer-flagged literals qualify: the double domain
   reads them as their exact value, which is what em_dbl would emit anyway. */
static int wn_is_const_d(WWT *w, int id)
{
    WNode *n = &w->nodes[id];

    if (n->op == WN_CONST)
        return 1;
    return n->op == WN_ICONST && n->is_int
        && (double)n->ival == (double)(int64_t)n->ival;
}

static double wn_const_d(WWT *w, int id)
{
    WNode *n = &w->nodes[id];

    return n->op == WN_CONST ? n->c : (double)n->ival;
}

/* the right-hand side of `k = <lhs-chain involving k> op <rest>`: the
   left spine re-uses the local's own register as the destination, so the
   whole chain costs one load of the non-local operands and no write-back.
   Returns the register holding the result, or -1 (caller falls back). */
static int em_store_rhs(WWEmit *e, int node, int hint, int k)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    WNode *left;
    int op, spilled, rb, lv;

    if (n->op != WN_BIN || WB_IS_CMP(n->wb) || n->wb == WB_MOD
        || (n->wb >= WB_AND && n->wb <= WB_SAR))
        return -1;
    left = &w->nodes[n->a];
    /* The chain bottoms out at a local.

       Case 1 (the original base case): that local is the one being stored, so
       the destination register already holds it and the operation is in place.

       Case 2: it is a *different* local (`a = b + 1`, the shape locals.js is
       made of). The destination holds a's old value, which this store
       overwrites anyway, so copy b into the destination and operate there -
       two instructions instead of the generic path's three (evaluate into a
       scratch, then move the result back).

       Case 2 is refused when the right operand is the local that lives in the
       destination: `y = x - y` would copy x over y and then subtract the new y
       from itself. That shape takes the generic path, which evaluates into a
       scratch. */
    if (left->op == WN_LOC && e->an->node_reg[n->a] >= 0 &&
        (left->aux == (int32_t)k ||
         (e->an->node_reg[n->a] != hint &&
          !(w->nodes[n->b].op == WN_LOC && e->an->node_reg[n->b] == hint)))) {
        int lreg = e->an->node_reg[n->a];

        /* The sibling's call would clobber the destination - but only if it
           is volatile. Deciding this BEFORE the right side is evaluated also
           matters: checking afterwards spills and immediately reloads with
           the operand already in hand, a store-load pair with nothing between
           it, on every trip of the loop. */
        spilled = w->nodes[n->b].has_call && ww_needs_spill(hint);
        /* Copy first, then spill the copy: the spill slot belongs to the
           destination, so it has to hold the value that is about to be
           operated on, not the one it replaces. */
        if (left->aux != (int32_t)k && !ww_movsd_rr(c, hint, lreg))
            return -1;
        if (spilled
            && !ww_movsd_rsp(c, hint, n->spill_off, 1))
            return -1;
        switch (n->wb) {
        case WB_ADD: op = 0x58; break;
        case WB_SUB: op = 0x5C; break;
        case WB_MUL: op = 0x59; break;
        default:     op = 0x5E; break;
        }
        /* a pool constant as the right operand rides in the instruction: no
           register claimed, no separate load */
        if (!spilled && !w->nodes[n->b].has_call && wn_is_const_d(w, n->b)) {
            if (!ww_fbin_mem(c, op, hint, wn_const_d(w, n->b)))
                return -1;
            return hint;
        }
        /* A right operand that is itself a local already in a register: use it
           where it is. em_dbl would allocate a scratch and copy it there,
           which in `t = a + b` is a register move with nothing between it and
           the addsd that consumes it. The register is not freed here - it
           belongs to the local, not to this expression. */
        if (w->nodes[n->b].op == WN_LOC && e->an->node_reg[n->b] >= 0 &&
            !spilled) {
            if (!ww_fbin(c, op, hint, e->an->node_reg[n->b]))
                return -1;
            return hint;
        }
        rb = em_dbl(e, n->b);
        if (rb < 0)
            return -1;
        if (spilled && !ww_movsd_rsp(c, hint, n->spill_off, 0)) {
            em_xmm_free(e, rb);
            return -1;
        }
        if (!ww_fbin(c, op, hint, rb)) {
            em_xmm_free(e, rb);
            return -1;
        }
        em_xmm_free(e, rb);
        return hint;
    }
    if (left->op == WN_BIN && !WB_IS_CMP(left->wb) && left->wb != WB_MOD
        && !(left->wb >= WB_AND && left->wb <= WB_SAR)) {
        /* the chain continues down the left spine */
        lv = em_store_rhs(e, n->a, hint, k);
        if (lv < 0)
            return -1;
        /* same rule as above: spill only what a call can actually clobber */
        spilled = w->nodes[n->b].has_call && ww_needs_spill(lv);
        if (spilled && !ww_movsd_rsp(c, lv, n->spill_off, 1))
            return -1;
        switch (n->wb) {
        case WB_ADD: op = 0x58; break;
        case WB_SUB: op = 0x5C; break;
        case WB_MUL: op = 0x59; break;
        default:     op = 0x5E; break;
        }
        if (!spilled && !w->nodes[n->b].has_call && wn_is_const_d(w, n->b)) {
            if (!ww_fbin_mem(c, op, lv, wn_const_d(w, n->b)))
                return -1;
            return lv;
        }
        rb = em_dbl(e, n->b);
        if (rb < 0)
            return -1;
        if (spilled && !ww_movsd_rsp(c, lv, n->spill_off, 0))
            return -1;
        switch (n->wb) {
        case WB_ADD: op = 0x58; break;
        case WB_SUB: op = 0x5C; break;
        case WB_MUL: op = 0x59; break;
        default:     op = 0x5E; break;
        }
        if (!ww_fbin(c, op, lv, rb)) {
            em_xmm_free(e, rb);
            return -1;
        }
        em_xmm_free(e, rb);
        return lv;
    }
    return -1;
}

/* emit a node into the double domain; returns an xmm (0 = xmm0), or -1 */
static int em_dbl(WWEmit *e, int node)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    int r;

    /* An integer literal in a double context is just a double literal, and it
       has to be checked BEFORE the is_int branch below: every small literal is
       a WN_ICONST with is_int set, so it would otherwise be materialised as
       `mov $v,%ecx` + `cvtsi2sd %ecx,%xmm` - two instructions and a GPR claim
       for a value known at compile time. Every counted loop ends with
       `i = i + 1`. */
    if (n->op == WN_ICONST) {
        r = em_xmm_alloc(e);
        if (r < 0 || !ww_load_const_d(c, r, (double)n->ival))
            return -1;
        return r;
    }
    /* Only nodes em_int can actually lower belong here. WN_TEMP is the one
       node whose is_int flag is never set (its slot always holds a double), but
       a stale flag would send this into em_int, which has no WN_TEMP case and
       would call straight back - unbounded mutual recursion, and the crash
       showed up as a stack overflow during compilation of a `switch`. */
    if (n->is_int && n->op != WN_TEMP) {
        int g = em_int(e, node);

        if (g < 0)
            return -1;
        r = em_xmm_alloc(e);
        if (r < 0 || !(n->is_u32 ? ww_cvtsi2sd_u32(c, r, g)
                                 : ww_cvtsi2sd_rr(c, r, g))) {
            em_gpr_free(e, g);
            return -1;
        }
        em_gpr_free(e, g);
        return r;
    }
    switch (n->op) {
    case WN_CONST:
        r = em_xmm_alloc(e);
        if (r < 0 || !ww_load_const_d(c, r, n->c))
            return -1;
        return r;
    case WN_ARG:
        r = em_xmm_alloc(e);
        if (r < 0 || !ww_movsd_arg(c, r, n->aux * 8, 0))
            return -1;
        return r;
    case WN_LOC: {
        int reg = e->an->node_reg[node];

        r = em_xmm_alloc(e);
        if (r < 0)
            return -1;
        if (reg >= 0) {
            if (!ww_movsd_rr(c, r, reg))
                return -1;
        } else if (e->an->loc_is_int[n->aux]) {
            /* the home slot holds an int32: widen it, no canary needed - the
               value never left the int domain */
            int g = em_gpr_alloc(e);

            if (g < 0 || !ww_mov32_rsp(c, g, e->fr->off_locals + n->aux * 8, 0)
                || !ww_cvtsi2sd_rr(c, r, g))
                return -1;
            em_gpr_free(e, g);
        } else if (!ww_movsd_rsp(c, r, e->fr->off_locals + n->aux * 8, 0)) {
            return -1;
        }
        return r;
    }
    case WN_TEMP:
        /* A materialised temp is written once (WS_MAT) and read here. Reading
           it straight into a scratch is exactly right - but the WS_MAT arm
           used to emit `movsd [slot], xmm` for a value that was *already* in
           the local's own register, and the chain of four identities in
           ident.js then produced six store-load pairs through one slot with
           no arithmetic between them. See the WS_MAT arm. */
        r = em_xmm_alloc(e);
        if (r < 0 || !ww_movsd_rsp(c, r, e->fr->off_stack + n->aux * 8, 0))
            return -1;
        return r;
    case WN_CREF: {
        int g = em_gpr_alloc(e);
        int32_t cell = e->fr->off_cells + n->aux * 8;

        if (g < 0)
            return -1;
        r = em_xmm_alloc(e);
        if (r < 0) {
            em_gpr_free(e, g);
            return -1;
        }
        /* rax = cell; tag 8 -> double, tag 0 -> int32, else deopt.
           movsd_gpr is 6 bytes (F2 REX 0F op modrm d8): jne skips 6+2 = 8;
           jmp skips cmp(6) + jcc32(6) + cvtsi2sd(5) = 17 */
        if (!ww_mov64_rsp(c, g, cell, 0)
            || !ww_cmp_cell_tag(c, 8)
            || !ww_b(c, (uint8_t)(0x70 | CC_NE)) || !ww_b(c, 8)
            || !ww_movsd_gpr(c, r, g, 0, 0)
            || !ww_b(c, 0xEB) || !ww_b(c, 17)
            || !ww_cmp_cell_tag(c, 0)
            || !ww_jcc_label(c, CC_NE, e->deopt_stmt)
            || !ww_cvtsi2sd_gpr(c, r, g))
            return -1;
        em_gpr_free(e, g);
        return r;
    }
    case WN_BIN: {
        int ra, rb, spilled = 0, op;

        if (n->wb == WB_MOD)
            return em_mod(e, node);
        switch (n->wb) {
        case WB_ADD: op = 0x58; break;
        case WB_SUB: op = 0x5C; break;
        case WB_MUL: op = 0x59; break;
        default:     op = 0x5E; break;      /* WB_DIV */
        }
        ra = em_dbl(e, n->a);
        if (ra < 0)
            return -1;
        if (w->nodes[n->b].has_call && ww_needs_spill(ra)) {
            if (!ww_movsd_rsp(c, ra, n->spill_off, 1)) {
                em_xmm_free(e, ra);
                return -1;
            }
            em_xmm_free(e, ra);
            spilled = 1;
        }
        rb = em_dbl(e, n->b);
        if (rb < 0) {
            em_xmm_free(e, ra);
            return -1;
        }
        if (spilled) {
            ra = em_xmm_alloc(e);
            if (ra < 0 || !ww_movsd_rsp(c, ra, n->spill_off, 0))
                return -1;
        }
        if (!ww_fbin(c, op, ra, rb))
            return -1;
        em_xmm_free(e, rb);
        return ra;
    }
    case WN_NEG: {
        int rx = em_dbl(e, n->a);

        if (rx < 0 || !ww_negsd(c, rx))
            return -1;
        return rx;
    }
    case WN_SELFCALL:
        if (em_selfcall(e, node) < 0)
            return -1;
        return 0;                           /* xmm0 */
    default:
        /* everything else is int-domain (comparisons, bitwise, ToInt32,
           !, ~): produce the int value and convert */
        {
            int g = em_int(e, node);

            if (g < 0)
                return -1;
            r = em_xmm_alloc(e);
            if (r < 0 || !(n->is_u32 ? ww_cvtsi2sd_u32(c, r, g)
                                     : ww_cvtsi2sd_rr(c, r, g))) {
                em_gpr_free(e, g);
                return -1;
            }
            em_gpr_free(e, g);
            return r;
        }
    }
}

/* emit a node into the int domain; returns a gpr, or -1 */
static int em_int(WWEmit *e, int node)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WNode *n = &w->nodes[node];
    int ra_i, rb_i, spilled, sh_op, op;

    switch (n->op) {
    case WN_ICONST: {
        int g = em_gpr_alloc(e);

        if (g < 0 || !ww_mov_r32_imm(c, g, n->ival))
            return -1;
        return g;
    }
    case WN_LOC:
        /* an int-resident local: one 32-bit load, no conversion and no canary
           - the value was never a double, so it cannot be out of range */
        if (e->an->loc_is_int[n->aux]) {
            int g = em_gpr_alloc(e);

            if (g < 0 || !ww_mov32_rsp(c, g, e->fr->off_locals + n->aux * 8, 0))
                return -1;
            return g;
        }
        break;
    case WN_BIN:
        if (WB_IS_CMP(n->wb))
            return em_cmp_gpr(e, node);
        if (!(n->wb >= WB_AND && n->wb <= WB_SAR))
            break;                          /* a double binop: convert */
        ra_i = em_int(e, n->a);
        if (ra_i < 0)
            return -1;
        spilled = 0;
        if (w->nodes[n->b].has_call) {
            if (!ww_mov64_rsp(c, ra_i, n->spill_off, 1)) {
                em_gpr_free(e, ra_i);
                return -1;
            }
            em_gpr_free(e, ra_i);
            spilled = 1;
        }
        rb_i = em_int(e, n->b);
        if (rb_i < 0) {
            em_gpr_free(e, ra_i);
            return -1;
        }
        if (spilled) {
            ra_i = em_gpr_alloc(e);
            if (ra_i < 0 || !ww_mov64_rsp(c, ra_i, n->spill_off, 0))
                return -1;
        }
        switch (n->wb) {
        case WB_AND: op = 0x21; sh_op = 0; break;
        case WB_OR:  op = 0x09; sh_op = 0; break;
        case WB_XOR: op = 0x31; sh_op = 0; break;
        case WB_SHL: op = 0;    sh_op = 4; break;
        case WB_SHR: op = 0;    sh_op = 5; break;   /* logical: >>> */
        default:     op = 0;    sh_op = 7; break;   /* arithmetic: >> */
        }
        if (sh_op) {
            /* The shift count lives in cl, so the count operand has to end up
               there - and if the VALUE is already in rcx (an int-resident
               local loaded into the first free GPR is exactly that), moving
               the count into cl overwrites it. The value moves out first. */
            if (ra_i == X_RCX) {
                int g = em_gpr_alloc(e);

                if (g < 0 || !ww_mov_rr32(c, g, ra_i)) {
                    em_gpr_free(e, ra_i);
                    return -1;
                }
                em_gpr_free(e, ra_i);
                ra_i = g;
            }
            if (rb_i != X_RCX) {
                if (!ww_mov_rr32(c, X_RCX, rb_i)) {
                    em_gpr_free(e, ra_i);
                    return -1;
                }
                em_gpr_free(e, rb_i);
            } else {
                e->gpr_free &= ~(1u << 0);      /* rcx held as the count */
            }
            if (!ww_shift_cl(c, sh_op, ra_i))
                return -1;
            if (rb_i == X_RCX)
                e->gpr_free |= 1u << 0;
        } else {
            if (!ww_alu_rr(c, op, ra_i, rb_i))
                return -1;
            em_gpr_free(e, rb_i);
        }
        return ra_i;
    case WN_TOI32: {
        /* Read the operand without copying it. When the source is a local
           living in a pool register, em_dbl would allocate a scratch and
           `movsd` into it before the conversion - one instruction per trip,
           and the copy then has to be written to the frame too because
           em_toi32 cannot tell it is callee-saved. Going through
           em_dbl_ro hands the pool register straight to cvttsd2si and lets
           em_toi32 skip the store entirely (see its comment). */
        int owned;
        int rx = em_dbl_ro(e, n->a, &owned);
        int g;

        if (rx < 0)
            return -1;
        g = em_toi32(e, rx);
        if (owned)
            em_xmm_free(e, rx);
        return g;
    }
    case WN_NOT: {
        int rx = em_dbl(e, n->a);
        int rz = em_xmm_alloc(e);
        int g = em_gpr_alloc(e);

        if (rx < 0 || rz < 0 || g < 0)
            return -1;
        if (!ww_load_const_d(c, rz, 0.0) || !ww_ucomis(c, rx, rz)
            || !ww_setcc(c, CC_E, g) || !ww_movzx_r32_r8(c, g, g))
            return -1;
        em_xmm_free(e, rx);
        em_xmm_free(e, rz);
        return g;
    }
    case WN_LNOT: {
        int ri = em_int(e, n->a);

        if (ri < 0 || !ww_not32(c, ri))
            return -1;
        return ri;
    }
    case WN_SELFCALL: {
        int rx;

        if (em_selfcall(e, node) < 0)
            return -1;
        rx = 0;
        {
            int g = em_toi32(e, rx);

            e->xmm_free |= 1u << 0;
            return g;
        }
    }
    default:
        break;
    }
    /* A double value into the int domain. WN_TEMP is excluded for the same
       reason em_dbl excludes it: its slot holds a double, so it must be loaded
       and converted, never handed back to em_dbl as an int-flagged node. */
    {
        int rx = em_dbl(e, node);

        if (rx < 0)
            return -1;
        return em_toi32(e, rx);
    }
}

/* ---- statements, prologue, epilogue ---- */

static int em_ret(WWEmit *e, int node)
{
    WWC *c = e->c;
    WNode *n = &e->w->nodes[node];

    if (n->is_int) {
        int g = em_int(e, node);

        if (g < 0)
            return 0;
        if (!(n->is_u32 ? ww_cvtsi2sd_u32(c, 0, g) : ww_cvtsi2sd_rr(c, 0, g)))
            return 0;
        em_gpr_free(e, g);
        return 1;
    }
    /* the double result may sit in any scratch xmm - the return convention
       is xmm0, and a fused accumulator (e.g. `a+b` adding into xmm1) leaves
       it exactly there. Borrowed xmm0 (self-call result) needs no move. */
    {
        int r = em_dbl(e, node);

        if (r < 0)
            return 0;
        if (r != 0) {
            if (!ww_movsd_rr(c, 0, r))
                return 0;
            em_xmm_free(e, r);
            e->xmm_free &= ~(1u << 0);
        }
        return 1;
    }
}

static int ww_emit_stmts(WWEmit *e)
{
    WWT *w = e->w;
    WWC *c = e->c;
    int i;
    unsigned char is_loop_head[8192];   /* ws ns is capped at 8192 */

    /* A loop head is a label some branch targets from further down (a back
       edge). Only those are worth aligning: aligning every label would pad
       the if/else chains that make up the rest of the function. This is a
       stack array on purpose - the loop below has twenty-odd `return 0`
       failure paths and a heap allocation would need a free on each. */
    memset(is_loop_head, 0, sizeof(is_loop_head));
    for (i = 0; i < w->ns_body; i++) {
        WStmt *s = &w->stmts[i];
        int t;

        if (s->op != WS_BR && s->op != WS_CONDBR)
            continue;
        t = w->pos2stmt[s->tgt];
        while (t >= 0 && t < i && w->stmts[t].op != WS_LABEL)
            t--;
        if (t >= 0 && t < i)
            is_loop_head[t] = 1;
    }

    for (i = 0; i < w->ns_body; i++) {
        WStmt *s = &w->stmts[i];
        if (wwx64_dbg_env("WHALE_WWX64_DBG"))
            fprintf(stderr, "[wwx64] emit stmt %d/%d op=%d tgt=%d\n",
                    i, w->ns_body, s->op, s->tgt);
        switch (s->op) {
        case WS_LABEL:
            /* 16-byte align a loop head. A backward branch lands here on
               every trip, and a head that straddles a 16-byte fetch boundary
               costs more than the instructions in the body. Measured: the
               constant-operand work shortened minmax's core by 13 bytes, which
               moved its loop head from 0xe4 to 0xe0, and minmax ran 14.3%
               slower than the build whose head sat at 0xe4 - not because the
               head moved *away* from the boundary but because where exactly a
               hot loop sits in the fetch window decided it. Aligning the head
               makes that deterministic instead of a lottery. */
            if (is_loop_head[i]) {
                while (c->b.len & 15) {
                    if (!ww_b(c, 0x90))
                        return 0;
                }
            }
            e->label_code[i] = (int)c->b.len;
            break;
        case WS_STORE: {
            int reg = e->an->store_group[i];
            WNode *n = &w->nodes[s->a];
            int r;

            /* A constant RHS lands in the group's own register directly. The
               generic path below evaluates it into a scratch and then copies
               it across, which in a loop that re-runs the store costs a
               `movsd` plus a `vmovsd` per trip for a value known at compile
               time. */
            if (reg >= 0 && (n->op == WN_CONST || n->op == WN_ICONST)) {
                double cv = n->op == WN_CONST ? n->c : (double)n->ival;

                if (!ww_load_const_d(c, reg, cv))
                    return 0;
                break;
            }
            /* An int-resident local: the value is already an int32, so the
               store is one 32-bit write. Going through em_dbl would widen it
               to a double and every later read would narrow it back - the
               round trip this flag exists to remove. */
            if (e->an->loc_is_int[s->k]) {
                int g = em_int(e, s->a);

                if (g < 0)
                    return 0;
                if (!ww_mov32_rsp(c, g, e->fr->off_locals + s->k * 8, 1)) {
                    em_gpr_free(e, g);
                    return 0;
                }
                em_gpr_free(e, g);
                break;
            }
            /* `k = k op ...` chains: the local's register is the
               accumulator, no load of the old value and no write-back */
            if (reg >= 0 && !n->is_int) {
                r = em_store_rhs(e, s->a, reg, s->k);
                if (r >= 0)
                    break;
            }
            /* em_dbl already lowers a double literal, an int literal and an
               is_int node to the narrowest encoding each allows; the copy of
               that logic which used to sit here sent every int-flagged store
               through mov+cvtsi2sd, so `var i = 0` cost two instructions and a
               GPR claim where one pool load does. */
            r = em_dbl(e, s->a);
            if (r < 0)
                return 0;
            if (reg >= 0) {
                /* the ELS group's register is the local's home for the
                   whole group extent - write it directly */
                if (!ww_movsd_rr(c, reg, r)) {
                    em_xmm_free(e, r);
                    return 0;
                }
            } else if (!ww_movsd_rsp(c, r, e->fr->off_locals + s->k * 8, 1)) {
                em_xmm_free(e, r);
                return 0;
            }
            em_xmm_free(e, r);
            break;
        }
        case WS_CONDBR: {
            WNode *n = &w->nodes[s->a];
            int tgt = w->pos2stmt[s->tgt];
            int sense = s->sense;

            if (n->op == WN_BIN && WB_IS_CMP(n->wb)) {
                /* compare-branch fusion: no 0/1 materialisation at all */
                int ra, rb, spilled = 0, cc_true, cc_false, swap, parity = 0;
                int ra_owned = 1;

                switch (n->wb) {
                case WB_LT: cc_true = CC_A;  cc_false = CC_BE; swap = 1; break;
                case WB_LE: cc_true = CC_AE; cc_false = CC_B;  swap = 1; break;
                case WB_GT: cc_true = CC_A;  cc_false = CC_BE; swap = 0; break;
                case WB_GE: cc_true = CC_AE; cc_false = CC_B;  swap = 0; break;
                case WB_EQ: cc_true = CC_E;  cc_false = CC_NE; swap = 0;
                            parity = 1; break;
                default:    cc_true = CC_NE; cc_false = CC_E;  swap = 0;
                            parity = 1; break;                  /* WB_NE */
                }
                ra = em_dbl_ro(e, n->a, &ra_owned);
                if (ra < 0)
                    return 0;
                if (w->nodes[n->b].has_call) {
                    /* the call would clobber the pool: read through a copy */
                    int c2 = em_dbl(e, n->a);

                    if (c2 < 0)
                        return 0;
                    if (!ww_movsd_rsp(c, c2, n->spill_off, 1)) {
                        em_xmm_free(e, c2);
                        return 0;
                    }
                    em_xmm_free(e, c2);
                    if (!ra_owned && ra != c2)
                        ;               /* nothing to free: ra is the group's */
                    spilled = 1;
                }
                rb = em_dbl(e, n->b);
                if (rb < 0) {
                    if (ra_owned)
                        em_xmm_free(e, ra);
                    return 0;
                }
                if (spilled) {
                    int nr = em_xmm_alloc(e);

                    if (nr < 0 || !ww_movsd_rsp(c, nr, n->spill_off, 0)) {
                        em_xmm_free(e, rb);
                        return 0;
                    }
                    ra = nr;
                    ra_owned = 1;
                }
                if (!ww_ucomis(c, swap ? rb : ra, swap ? ra : rb)) {
                    if (ra_owned)
                        em_xmm_free(e, ra);
                    em_xmm_free(e, rb);
                    return 0;
                }
                if (parity) {
                    /* eq/ne: unordered is false. sense 1 (jump when true):
                       jp over the jcc; sense 0: jp to the target, then the
                       ordered check */
                    if (sense) {
                        if (!ww_jp_over6(c)
                            || !ww_jcc_label(c, cc_true, tgt)) {
                            if (ra_owned)
                                em_xmm_free(e, ra);
                            em_xmm_free(e, rb);
                            return 0;
                        }
                    } else {
                        if (!ww_jcc_label(c, CC_P, tgt)
                            || !ww_jcc_label(c, cc_false, tgt)) {
                            if (ra_owned)
                                em_xmm_free(e, ra);
                            em_xmm_free(e, rb);
                            return 0;
                        }
                    }
                } else {
                    if (!ww_jcc_label(c, sense ? cc_true : cc_false, tgt)) {
                        if (ra_owned)
                            em_xmm_free(e, ra);
                        em_xmm_free(e, rb);
                        return 0;
                    }
                }
                if (ra_owned)
                    em_xmm_free(e, ra);
                em_xmm_free(e, rb);
            } else if (n->is_int) {
                int g = em_int(e, s->a);

                if (g < 0)
                    return 0;
                if (!ww_alu_rr(c, 0x85, g, g))              /* test */
                    return 0;
                if (!ww_jcc_label(c, sense ? CC_NE : CC_E, tgt))
                    return 0;
                em_gpr_free(e, g);
            } else {
                /* a double value: falsy = 0 or NaN = exactly ZF after
                   ucomisd against 0.0 */
                int r = em_dbl(e, s->a);
                int rz = em_xmm_alloc(e);

                if (r < 0 || rz < 0)
                    return 0;
                if (!ww_load_const_d(c, rz, 0.0) || !ww_ucomis(c, r, rz)) {
                    em_xmm_free(e, r);
                    em_xmm_free(e, rz);
                    return 0;
                }
                if (!ww_jcc_label(c, sense ? CC_NE : CC_E, tgt)) {
                    em_xmm_free(e, r);
                    em_xmm_free(e, rz);
                    return 0;
                }
                em_xmm_free(e, r);
                em_xmm_free(e, rz);
            }
            break;
        }
        case WS_BR:
            if (!ww_jmp_label(c, w->pos2stmt[s->tgt]))
                return 0;
            break;
        case WS_RET:
            if (!em_ret(e, s->a))
                return 0;
            if (!ww_jmp_label(c, e->epilogue_stmt))
                return 0;
            break;
        case WS_MAT: {
            WNode *n = &w->nodes[s->a];
            int r;

            if (n->is_int) {
                int g = em_int(e, s->a);

                if (g < 0)
                    return 0;
                r = em_xmm_alloc(e);
                if (r < 0 || !(n->is_u32 ? ww_cvtsi2sd_u32(c, r, g)
                                         : ww_cvtsi2sd_rr(c, r, g))) {
                    em_gpr_free(e, g);
                    return 0;
                }
                em_gpr_free(e, g);
            } else {
                r = em_dbl(e, s->a);
                if (r < 0)
                    return 0;
            }
            if (!ww_movsd_rsp(c, r, e->fr->off_stack + s->tgt * 8, 1)) {
                em_xmm_free(e, r);
                return 0;
            }
            em_xmm_free(e, r);
            break;
        }
        case WS_DEOPT:
            /* emitted by ww_emit_all as the shared exit */
            break;
        default:
            return 0;
        }
    }
    return 1;
}

static void ww_frame_build(WWEmit *e, WWFrame *fr)
{
    WWT *w = e->w;
    int off = 32;                   /* shadow space for our own calls */
    int i, raw;

    e->fr = fr;
    fr->n_spill = 0;
    fr->n_callargs = 0;
    for (i = 0; i < w->nn; i++) {
        WNode *n = &w->nodes[i];

        if (n->op == WN_SELFCALL) {
            n->spill_off = 0;
            fr->n_callargs += n->aux;
        } else if (n->has_call && n->op != WN_TOI32) {
            n->spill_off = -1;
            fr->n_spill++;
        }
    }
    fr->off_ctx = off;      off += 8;
    fr->off_args = off;     off += 8;
    fr->off_deopt = off;    off += 8;
    fr->off_varrefs = off;  off += 8;
    fr->off_scdeopt = off;  off += 8;
    fr->off_cells = off;    off += 32;
    fr->off_mod_a = off;    off += 8;
    fr->off_mod_b = off;    off += 8;
    fr->off_toi = off;      off += 8;
#if !WWABI_WIN
    fr->off_poolsave = off; off += WW_POOL_REGS * 8;
#endif
    fr->off_locals = off;   off += w->var_count * 8;
    fr->off_stack = off;    off += w->info->stack_size * 8;
    fr->off_calls = off;    off += fr->n_callargs * 8;
    fr->off_spill = off;    off += fr->n_spill * 8;
    {
        int si = 0, ai = 0;

        for (i = 0; i < w->nn; i++) {
            WNode *n = &w->nodes[i];

            if (n->op == WN_SELFCALL) {
                n->spill_off = fr->off_calls + ai * 8;
                ai += n->aux;
            } else if (n->has_call && n->op != WN_TOI32) {
                n->spill_off = fr->off_spill + si * 8;
                si++;
            }
        }
    }
    off = (off + 15) & ~15;
    fr->off_xmm = off;
    off += 8 * 16;
    fr->off_r12 = off;      off += 8;
    fr->off_r13 = off;      off += 8;
    raw = off;
    fr->total = ((raw + 15) & ~15) + 8;
}

static int ww_movaps_save(WWC *c, int xmm, int32_t disp, int store)
{
    int op = store ? 0x29 : 0x28;

    if (!ww_b(c, (uint8_t)ww_rex(0, xmm >= 8, 0, 0)))
        return 0;
    if (!ww_b(c, 0x0F) || !ww_b(c, (uint8_t)op))
        return 0;
    if (disp >= -128 && disp <= 127) {
        if (!ww_b(c, (uint8_t)(0x44 | ((xmm & 7) << 3))))
            return 0;
        if (!ww_b(c, 0x24))
            return 0;
        return ww_b(c, (uint8_t)disp);
    }
    if (!ww_b(c, (uint8_t)(0x84 | ((xmm & 7) << 3))))
        return 0;
    if (!ww_b(c, 0x24))
        return 0;
    return ww_d32(c, disp);
}

static int ww_emit_prologue(WWEmit *e)
{
    WWT *w = e->w;
    WWC *c = e->c;
    WWFrame *fr = e->fr;
    unsigned m;
    int i, xmm_used = 0;

    if (wwx64_dbg_env("WHALE_WWX64_DBG"))
        fprintf(stderr, "[wwx64] pro: enter nn=%d ns=%d\n", w->nn, w->ns);
    for (i = 0; i < w->nn; i++) {
        if (wwx64_dbg_env("WHALE_WWX64_DBG"))
            fprintf(stderr, "[wwx64] pro: nreg[%d]=%d\n", i,
                    e->an->node_reg[i]);
        if (e->an->node_reg[i] >= WW_POOL_FIRST
            && e->an->node_reg[i] < WW_POOL_FIRST + WW_POOL_REGS)
            xmm_used |= 1u << (e->an->node_reg[i] - WW_POOL_FIRST);
    }
    for (i = 0; i < w->ns; i++) {
        if (wwx64_dbg_env("WHALE_WWX64_DBG"))
            fprintf(stderr, "[wwx64] pro: sgrp[%d]=%d\n", i,
                    e->an->store_group[i]);
        if (e->an->store_group[i] >= WW_POOL_FIRST
            && e->an->store_group[i] < WW_POOL_FIRST + WW_POOL_REGS)
            xmm_used |= 1u << (e->an->store_group[i] - WW_POOL_FIRST);
    }
    fr->xmm_used = xmm_used;

    if (!ww_b(c, 0x48) || !ww_b(c, 0x81) || !ww_b(c, 0xEC)
        || !ww_d32(c, fr->total))
        return 0;
    if (wwx64_dbg_env("WHALE_WWX64_DBG"))
        fprintf(stderr, "[wwx64] pro: sub emitted\n");
    if (!ww_mov64_rsp(c, X_R12, fr->off_r12, 1)
        || !ww_mov64_rsp(c, X_R13, fr->off_r13, 1))
        return 0;
    if (wwx64_dbg_env("WHALE_WWX64_DBG"))
        fprintf(stderr, "[wwx64] pro: r12r13 saved\n");
#if WWABI_WIN
    if (!ww_mov64_rsp(c, X_RCX, fr->off_ctx, 1)
        || !ww_mov64_rsp(c, X_RDX, fr->off_args, 1)
        || !ww_mov64_rsp(c, X_R9, fr->off_deopt, 1))
        return 0;
    if (!ww_mov_r64_rr(c, X_R13, X_R8))         /* r13 = An */
        return 0;
    if (!ww_mov64_rsp(c, X_RAX, fr->total + 48, 0)
        || !ww_mov64_rsp(c, X_RAX, fr->off_varrefs, 1))
        return 0;
#else
    /* SysV: rdi=ctx rsi=args rdx=An rcx=deopt r8=ret_obj r9=var_refs */
    if (!ww_mov64_rsp(c, WW_PREG_CTX, fr->off_ctx, 1)
        || !ww_mov64_rsp(c, WW_PREG_ARGS, fr->off_args, 1)
        || !ww_mov64_rsp(c, WW_PREG_DEOPT, fr->off_deopt, 1))
        return 0;
    if (!ww_mov_r64_rr(c, X_R13, WW_PREG_AN))   /* r13 = An */
        return 0;
    if (!ww_mov64_rsp(c, WW_PREG_VREFS, fr->off_varrefs, 1))
        return 0;
#endif
    if (e->n_toi) {
        if (!ww_mov_r64_imm64(c, X_R12, 0x8000000000000000ULL))
            return 0;
    }
    /* Save only the pool registers this function actually uses. Saving all
       ten costs 11 bytes each here and another 11 in the epilogue, and most
       cores use three or four. The epilogue below reads the same mask, so the
       two halves stay symmetric. */
    for (i = 0; i < WW_POOL_REGS; i++) {
        if (!(fr->xmm_used & (1u << i)))
            continue;
        if (!ww_movaps_save(c, WW_POOL_FIRST + i, fr->off_xmm + i * 16, 1))
            return 0;
    }
    if (wwx64_dbg_env("WHALE_WWX64_DBG"))
        fprintf(stderr, "[wwx64] pro: params saved\n");
    if (w->var_count > 0) {
        int r = em_xmm_alloc(e);

        if (r < 0 || !ww_load_const_d(c, r, 0.0 / 0.0))
            return 0;
        for (i = 0; i < w->var_count; i++) {
            /* An int-resident local starts at 0, not at the NaN bit pattern:
               it is read as an int32, and only the low half of the NaN is 0. */
            if (e->an->loc_is_int[i]) {
                int g = em_gpr_alloc(e);

                if (g < 0 || !ww_mov_r32_imm(c, g, 0)
                    || !ww_mov32_rsp(c, g, fr->off_locals + i * 8, 1)) {
                    if (g >= 0)
                        em_gpr_free(e, g);
                    em_xmm_free(e, r);
                    return 0;
                }
                em_gpr_free(e, g);
                continue;
            }
            if (!ww_movsd_rsp(c, r, fr->off_locals + i * 8, 1)) {
                em_xmm_free(e, r);
                return 0;
            }
        }
        em_xmm_free(e, r);
    }
    if (wwx64_dbg_env("WHALE_WWX64_DBG"))
        fprintf(stderr, "[wwx64] pro: nan init done\n");
    for (m = w->cell_used; m; m &= m - 1) {
        int idx = ww_lowest_bit(m);

#if WWABI_WIN
        if (!ww_mov64_rsp(c, X_RCX, fr->off_ctx, 0)
            || !ww_mov64_rsp(c, X_RDX, fr->off_varrefs, 0)
            || !ww_mov_r32_imm(c, X_R8, idx)
#else
        if (!ww_mov64_rsp(c, WW_PREG_CTX, fr->off_ctx, 0)
            || !ww_mov64_rsp(c, X_RSI, fr->off_varrefs, 0)
            || !ww_mov_r32_imm(c, X_RDX, idx)
#endif
            || !ww_call_abs(c, (void *)JS_WhaleVarRefPval)
            || !ww_mov64_rsp(c, X_RAX, fr->off_cells + idx * 8, 1))
            return 0;
    }
    return 1;
}

static int ww_emit_epilogue(WWEmit *e)
{
    WWC *c = e->c;
    WWFrame *fr = e->fr;
    int i;
    for (i = WW_POOL_REGS - 1; i >= 0; i--) {
        if (!(fr->xmm_used & (1u << i)))
            continue;
        if (!ww_movaps_save(c, WW_POOL_FIRST + i, fr->off_xmm + i * 16, 0))
            return 0;
    }
    if (!ww_mov64_rsp(c, X_R12, fr->off_r12, 0)
        || !ww_mov64_rsp(c, X_R13, fr->off_r13, 0))
        return 0;
    if (!ww_b(c, 0x48) || !ww_b(c, 0x81) || !ww_b(c, 0xC4)
        || !ww_d32(c, fr->total))
        return 0;
    return ww_b(c, 0xC3);
}

static int ww_emit_all(WWEmit *e)
{
    WWT *w = e->w;
    WWC *c = e->c;
    int i;

    e->label_code = (int *)malloc((size_t)(w->ns + 2) * sizeof(int));
    if (!e->label_code)
        return 0;
    for (i = 0; i < w->ns + 2; i++)
        e->label_code[i] = -1;
    /* the synthetic targets are known before the body emits: every return
       and deopt branch records its fixup against them */
    e->deopt_stmt = w->ns_body;
    e->epilogue_stmt = w->ns_body + 1;
    /* The ToInt32 canary has to be known BEFORE the prologue emits, because
       that is where r12 gets loaded. em_toi32() sets n_toi while the body is
       being emitted, which is far too late: the prologue had already decided
       r12 was not needed, so `cmp %eax,%r12d` compared against whatever r12
       happened to hold - and a match sends every iteration through the
       JS_WhaleToInt32 call. Scan the nodes first. */
    for (i = 0; i < w->nn; i++)
        if (w->nodes[i].op == WN_TOI32) {
            e->n_toi = 1;
            break;
        }
    if (!ww_emit_prologue(e))
        return 0;
    if (!ww_emit_stmts(e))
        return 0;
    /* the shared deopt exit: *deopt = 1; return 0.0 */
    e->label_code[e->deopt_stmt] = (int)c->b.len;
    if (!ww_mov64_rsp(c, X_RAX, e->fr->off_deopt, 0))
        return 0;
    if (!ww_b(c, 0xC7) || !ww_b(c, 0x00) || !ww_d32(c, 1))
        return 0;
    if (!ww_b(c, 0x66) || !ww_b(c, 0x0F) || !ww_b(c, 0xEF)
        || !ww_b(c, 0xC0))
        return 0;
    e->label_code[e->epilogue_stmt] = (int)c->b.len;
    if (!ww_emit_epilogue(e))
        return 0;
    /* After the epilogue's `ret`, so the block is never fallen into: the only
       way in is the `call` at a ToInt32 site. */
    if (!ww_emit_toi_cold(e))
        return 0;
    for (i = 0; i < c->brs_n; i++) {
        WWBrFix *f = &c->brs[i];
        size_t target = (f->stmt < 0) ? 0 : (size_t)e->label_code[f->stmt];
        int64_t rel;

        if (f->stmt >= 0 && e->label_code[f->stmt] < 0)
            return 0;
        rel = (int64_t)target - (int64_t)(f->site + 4);
        if (rel < INT32_MIN || rel > INT32_MAX)
            return 0;
        memcpy(c->b.buf + f->site, &rel, 4);
    }
    return 1;
}

/* ======================================================================
 * 6. commit and the public entry
 * ==================================================================== */

typedef struct WWPage {
    void *mem;
    size_t size;
    struct WWPage *next;
} WWPage;

static WWPage *wwx64_pages;
static int wwx64_disabled;

/* The core entries, indexed by compile id. The wrapper reaches its core
   through whale_wwx64_call(id, ...) instead of a tcc_add_symbol'd pointer:
   tcc's relocate re-bases added-symbol values it considers section-bound
   (measured: +0x1000, the buffer-move delta), which corrupts a direct
   registration on the NEXT relocate. The dispatcher itself lives in the
   host executable - registered once at state creation, never rebased. */
typedef double (*WWEntry)(void *, JSValue *, double *, int *, JSValue *, void *);
static WWEntry *wwx64_entries;
static unsigned wwx64_entries_cap;
static unsigned wwx64_seq;
static int wwx64_lock;

#if defined(_MSC_VER)
#define WW_LOAD_PTR(p) ((void *)_InterlockedCompareExchangePointer((void * volatile *)(p), NULL, NULL))
#define WW_STORE_PTR(p, v) ((void)_InterlockedExchangePointer((void * volatile *)(p), (void *)(v)))
#define WW_LOAD_U(p) ((unsigned)_InterlockedCompareExchange((volatile LONG *)(p), 0, 0))
#define WW_STORE_U(p, v) ((void)_InterlockedExchange((volatile LONG *)(p), (LONG)(v)))
#define WW_XCHG_I(p, v) ((int)_InterlockedExchange((volatile LONG *)(p), (LONG)(v)))
#else
#define WW_LOAD_PTR(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define WW_STORE_PTR(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define WW_LOAD_U(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define WW_STORE_U(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define WW_XCHG_I(p, v) __atomic_exchange_n((p), (v), __ATOMIC_ACQUIRE)
#endif

static void wwx64_lock_acquire(void)
{
    while (WW_XCHG_I(&wwx64_lock, 1) != 0)
        ;
}

static void wwx64_lock_release(void)
{
    WW_STORE_U(&wwx64_lock, 0);
}

/* Caller holds wwx64_lock. Old tables are never freed: a concurrent caller
   may have loaded the old pointer before the swap and still index it; growth
   happens O(log n) times over the process lifetime. */
static int wwx64_publish(unsigned id, WWEntry fn)
{
    unsigned cap = WW_LOAD_U(&wwx64_entries_cap);
    WWEntry *tab = (WWEntry *)WW_LOAD_PTR(&wwx64_entries);

    if (id >= cap) {
        unsigned ncap = cap ? cap : 256;
        WWEntry *ntab;

        while (ncap <= id)
            ncap *= 2;
        ntab = (WWEntry *)calloc(ncap, sizeof(WWEntry));
        if (!ntab)
            return 0;
        if (tab && cap)
            memcpy(ntab, tab, (size_t)cap * sizeof(WWEntry));
        tab = ntab;
        /* Slot before table before cap: a caller loads cap then the table,
           so it can never pair the new cap with the old table. */
        WW_STORE_PTR(&tab[id], fn);
        WW_STORE_PTR(&wwx64_entries, tab);
        WW_STORE_U(&wwx64_entries_cap, ncap);
    } else {
        WW_STORE_PTR(&tab[id], fn);
    }
    return 1;
}

double whale_wwx64_call(int id, void *ctx, JSValue *args, double *An,
                        int *deopt, JSValue *ret_obj, void *var_refs)
{
    static int trace = -1;
    /* cap before table: matches the publish order (table, then cap). */
    unsigned cap = WW_LOAD_U(&wwx64_entries_cap);
    WWEntry *tab = (WWEntry *)WW_LOAD_PTR(&wwx64_entries);
    WWEntry fn = NULL;

    if (id > 0 && (unsigned)id < cap && tab)
        fn = (WWEntry)WW_LOAD_PTR(&tab[id]);

    /* Probed once, not per call. This is the dispatcher every compiled core
       goes through, so it is on the hottest path the emitter has; the CRT's
       getenv walks the whole environment block on every lookup, and a call
       that should be a few nanoseconds measured 2.4us with the probe inline.
       Measured: a 200k-iteration call loop in a top-level script 512ms against
       29ms with the emitter off - the entire gap was this one getenv. */
    if (trace < 0)
        trace = wwx64_dbg_env("WHALE_WWX64_TRACE");
    if (trace)
        fprintf(stderr, "[wwx64-call] id=%d -> %p (table %p)\n",
                id, (void *)fn, (void *)tab);
    if (!fn) {
        if (deopt)
            *deopt = 1;
        return 0.0;
    }
    return fn(ctx, args, An, deopt, ret_obj, var_refs);
}

static void wwx64_free_cache(WWT *w, WWAn *a, WWC *c)
{
    int i;

    if (w) {
        free(w->nodes);
        free(w->stmts);
        free(w->call_args);
        free(w->is_target);
        free(w->pos2stmt);
        free(w->pos_sp);
    }
    if (a) {
        if (a->loc) {
            for (i = 0; i < a->nlocal; i++) {
                free(a->loc[i].def_stmt);
                free(a->loc[i].def_site);
                free(a->loc[i].use_stmt);
                free(a->loc[i].use_node);
            }
        }
        free(a->loc);
        free(a->node_reg);
        free(a->node_group);
        free(a->store_group);
        free(a->loc_is_int);
        free(a->reach);
        free(a->kill);
        free(a->gen);
        free(a->site_local);
        free(a->site_loc);
    }
    if (c) {
        free(c->b.buf);
        free(c->fixes);
        free(c->brs);
    }
}

int whale_wwx64_last_id(void)
{
    return (int)WW_LOAD_U(&wwx64_seq);
}

int whale_wwx64_try(const JSWhaleFuncInfo *info, void **core_out)
{
    WWT w;
    WWAn an;
    WWC c;
    WWEmit e;
    WWFrame fr;
    uint8_t *image = NULL;
    size_t code_len, vec_off, pool_d_off, pool_i_off, image_len;
    int i, ok = 1;
    unsigned m, id = 0;

    if (!wwx64_isa_ready)
        wwx64_isa_detect();
    if (wwx64_disabled || !info || !core_out)
        return 0;
    if (wwx64_dbg_env("WHALE_WWX64_DBG") &&
        (!info->is_normal || info->stack_size > WW_MAX_STACK ||
         info->var_count > 512 || info->arg_count > 12 ||
         info->byte_code_len <= 0 || info->byte_code_len > 32768))
        fprintf(stderr, "[wwx64] entry gate: normal=%d stack=%d/%d var=%d arg=%d len=%d\n",
                info->is_normal, info->stack_size, WW_MAX_STACK,
                info->var_count, info->arg_count, info->byte_code_len);
    if (!info->is_normal
        || info->stack_size > WW_MAX_STACK
        || info->var_count > 512
        || info->arg_count > 12
        || info->byte_code_len <= 0
        || info->byte_code_len > 32768)
        return 0;

    memset(&w, 0, sizeof(w));
    memset(&an, 0, sizeof(an));
    memset(&c, 0, sizeof(c));
    memset(&e, 0, sizeof(e));
    w.info = info;
    w.arg_count = info->arg_count;
    w.var_count = info->var_count;
    w.expr_max = WW_DEFAULT_EXPR_MAX;

    /* the single walk over the bytecode: builds the statement cache, or
       returns 0 on anything outside the numeric-leaf subset */
    if (!wwx64_walk(&w))
        goto fail;

    /* WS_DEOPT then the epilogue label: synthetic statements so the branch
       fixups can name them like any label */
    {
        WStmt s;

        s.op = WS_DEOPT; s.sense = 0; s.k = 0; s.a = 0; s.tgt = 0;
        if (ws_new(&w, &s) < 0)
            goto fail;
        s.op = WS_LABEL;
        if (ws_new(&w, &s) < 0)
            goto fail;
    }
    w.ns_body = w.ns - 2;

    if (!wwan_init(&an, &w))
        goto fail;
    wwx64_fold_const_locals(&w);
    wwx64_fold_const_stmts(&w);
    wwx64_collect(&an);
    /* one def site per definition, numbered in (local, def) order; sites
       carry their statement through site_loc[] (several sites can share
       statement 0 - the prologue definitions) */
    {
        int site = 0;

        for (i = 0; i < an.nlocal; i++) {
            WWLocal *l = &an.loc[i];
            int j;

            for (j = 0; j < l->ndefs; j++)
                l->def_site[j] = site++;
        }
        an.nsite = site;
        an.site_loc = (int *)malloc((size_t)(an.nsite + 1) * sizeof(int));
        an.site_local = (int *)malloc((size_t)(an.nsite + 1) * sizeof(int));
        if (!an.site_loc || !an.site_local)
            goto fail;
        for (i = 0; i < an.nsite; i++) {
            an.site_loc[i] = -1;
            an.site_local[i] = -1;
        }
        for (i = 0; i < an.nlocal; i++) {
            WWLocal *l = &an.loc[i];
            int j;

            for (j = 0; j < l->ndefs; j++) {
                an.site_loc[l->def_site[j]] = l->def_stmt[j];
                an.site_local[l->def_site[j]] = i;
            }
        }
    }
    if (w.fail)
        goto fail;
    wwx64_collect_uses(&an);
    wwx64_reach(&an);
    if (w.fail)
        goto fail;
    if (!wwx64_allocate(&an))
        goto fail;

    e.an = &an;
    e.w = &w;
    e.c = &c;
    ww_frame_build(&e, &fr);
    e.xmm_free = 0x3F;
    e.gpr_free = 0x3F;
    ok = ww_emit_all(&e);
    free(e.label_code);
    if (!ok)
        goto fail;

    /* final image: [code][pad16][vec16][doubles][int32s] */
    code_len = c.b.len;
    vec_off = (code_len + 15) & ~(size_t)15;
    pool_d_off = vec_off + 16;
    pool_i_off = pool_d_off + (size_t)c.pool_d_n * 8;
    image_len = pool_i_off + (size_t)c.pool_i_n * 4;
#ifdef _WIN32
    image = (uint8_t *)VirtualAlloc(NULL, image_len,
                                    MEM_COMMIT | MEM_RESERVE,
                                    PAGE_EXECUTE_READWRITE);
#else
    image = (uint8_t *)mmap(NULL, image_len,
                            PROT_READ | PROT_WRITE | PROT_EXEC,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (image == MAP_FAILED)
        image = NULL;
#endif
    if (!image)
        goto fail;
    memcpy(image, c.b.buf, code_len);
    {
        /* The sign bit has to sit in the LOW lane: ww_negsd uses xorpd, which
           xors all 128 bits, and the value being negated lives in the low 64
           (everything here is a scalar double). With the mask in the high lane
           the xor hit the unused half and `-1e30` stayed `+1e30` - minmax's
           `var hi = -1e30` came out positive and `hi - lo` returned ~1e30. */
        uint64_t vec[2] = { 0x8000000000000000ULL, 0 };

        memcpy(image + vec_off, vec, 16);
        for (i = 0; i < c.pool_d_n; i++)
            memcpy(image + pool_d_off + (size_t)i * 8, &c.pool_d[i], 8);
        for (i = 0; i < c.pool_i_n; i++)
            memcpy(image + pool_i_off + (size_t)i * 4, &c.pool_i[i], 4);
    }
    for (i = 0; i < c.fixes_n; i++) {
        WWRipFix *f = &c.fixes[i];
        size_t target;
        int64_t rel;

        switch (f->kind) {
        case 1: target = pool_d_off + (size_t)f->idx * 8; break;
        case 2: target = pool_i_off + (size_t)f->idx * 4; break;
        case 3: target = vec_off; break;
        default: ok = 0; break;
        }
        if (!ok)
            goto fail;
        rel = (int64_t)target - (int64_t)(f->site + 4);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            ok = 0;
            goto fail;
        }
        memcpy(image + f->site, &rel, 4);
    }
    {
        WWPage *pg = (WWPage *)malloc(sizeof(WWPage));

        if (!pg) {
            ok = 0;
            goto fail;
        }
        /* Sync the instruction cache before the entry becomes reachable: a
           caller that sees the id must not be able to jump into an image whose
           bytes are still in the data cache. Publishing first left that window
           open on every other core. */
#ifdef _WIN32
        FlushInstructionCache(GetCurrentProcess(), image, image_len);
#else
        __builtin___clear_cache((char *)image, (char *)image + image_len);
#endif
        wwx64_lock_acquire();
        id = WW_LOAD_U(&wwx64_seq) + 1;
        if (!wwx64_publish(id, (WWEntry)image)) {
            wwx64_lock_release();
            free(pg);
            ok = 0;
            goto fail;
        }
        pg->mem = image;
        pg->size = image_len;
        pg->next = wwx64_pages;
        wwx64_pages = pg;
        /* Seq last: a caller that sees id must see its slot and the page
           that keeps the image alive. */
        WW_STORE_U(&wwx64_seq, id);
        wwx64_lock_release();
    }

    if (wwx64_dbg_env("WHALE_WWX64_STATS")) {
        int ngroups = 0;

        for (i = 0; i < an.nlocal; i++)
            ;
        (void)ngroups;
        fprintf(stderr,
                "[wwx64] #%u nodes=%d stmts=%d sites=%d spilled=%d "
                "xmm=%d code=%d selfcalls=%d core=%p total=%d\n",
                id, w.nn, w.ns, an.nsite, an.spilled_groups,
                fr.xmm_used, (int)code_len, w.n_selfcall,
                (void *)image, (int)fr.total);
    }
    if (wwx64_dbg_env("WHALE_WWX64_DUMP")) {
        char path[512];
        FILE *f;

        snprintf(path, sizeof(path), "%s/wwx64_%u.bin",
                 getenv("WHALE_WWX64_DUMP"), id);
        f = fopen(path, "wb");
        if (f) {
            fwrite(image, 1, code_len, f);
            fclose(f);
        }
    }

    wwx64_free_cache(&w, &an, &c);
    *core_out = image;
    return 1;
fail:
    /* The mapping is not in wwx64_pages unless the publish block reached the
       link, so the only owner on every other exit is this function. */
    if (image) {
#ifdef _WIN32
        VirtualFree(image, 0, MEM_RELEASE);
#else
        munmap(image, image_len);
#endif
    }
    wwx64_free_cache(&w, &an, &c);
    return 0;
}

int whale_wwx64_enabled(void)
{
    const char *s;

    if (!wwx64_isa_ready)
        wwx64_isa_detect();
    /* On by default. It used to be opt-in because the emitter was behind on
       the integer-loop shapes (ident / branch / loop_sum) - TCC unrolls those
       loops 4x and mirrors the counter into a GPR, which this emitter did not
       do. That no longer holds: after <173> (the local-index decode, which had
       been declining every function with a local past slot 3) and <175>
       (constant propagation), the measured numbers are ident 7ms vs 13,
       branch 42 vs 48, loop_sum 45 vs 47 - the emitter is ahead on all three,
       and ahead or at parity on every other case it takes over (arith 61 vs
       TCC 97, minmax 41 vs 61, fib 47 vs 91; perftest, WHALE_NO_MEMO=1).

       WHALE_WWX64=0 still turns it off (A/B switch), and any other value
       turns it back on. */
    s = getenv("WHALE_WWX64");
    return !(s && *s == '0');
}

#endif /* WHALE_JIT_AVAILABLE */
