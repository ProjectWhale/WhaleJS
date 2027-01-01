/*
 * WhaleJS 对外接口单元测试。
 * 无框架：CHECK 失败即打印并让进程以非 0 退出。
 * 构建：xmake run whale_test
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "quickjs.h"
#include "whalejs.h"
#include "libtcc.h"

/* iface helper: skip the CRT libraries for a state (every external the JIT
   needs is a host symbol, so no libtcc1-64.a has to exist) */
extern void JS_WhaleTccNoStdLibs(TCCState *s);

static int failures;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* 求值一段必须返回数字的 JS；出错记为失败并返回 -1 */
static double eval_number(JSContext *ctx, const char *src)
{
    JSValue v = JS_Eval(ctx, src, strlen(src), "<whale-test>", JS_EVAL_TYPE_GLOBAL);
    double d = -1.0;

    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);
        printf("FAIL eval 抛异常: %s -> %s\n", src, s ? s : "?");
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        failures++;
    } else if (!JS_IsNumber(v)) {
        printf("FAIL eval 结果不是数字: %s\n", src);
        failures++;
    } else {
        JS_ToFloat64(ctx, &d, v);
    }
    JS_FreeValue(ctx, v);
    return d;
}

/* 纯计算（热点候选）、控制流、字符串三条语义样本 */
#define SRC_FIB  "function fib(n){return n<2?n:fib(n-1)+fib(n-2)} fib(20)"
#define SRC_LOOP "var s=0; for (var i=0;i<1000;i++) s+=i; s"
#define SRC_STR  "('a'+'b'+[1,2,3].join('-')).length"

/*
 * TCC 后端自检：证明 libtcc 已经链进来，且能在运行期把 C 源码编成机器码直接调用。
 * 这是 JIT 的地基——真正的字节码→C 翻译还没接。
 */
static void check_tcc_backend(void)
{
    TCCState *s = tcc_new();
    int (*add)(int, int);
    int (*fib)(int);
    int (*next)(void);
    int rc;

    CHECK(s != NULL);
    if (!s)
        return;

    /* 不需要任何 tcc 运行期目录：生成的 C 不引用外部符号，CRT 也不链接。
       这里刻意不设 include/library path——一旦设了，TinyCC 会去磁盘上找
       libtcc1-*.a，那正是发布版不该发生的事。 */
    JS_WhaleTccNoStdLibs(s);
    tcc_set_output_type(s, TCC_OUTPUT_MEMORY);

    rc = tcc_compile_string(s,
                            "static int count = 12; int whale_next(void){ return ++count; }\n"
                            "int whale_add(int a, int b){ return a + b; }\n"
                            "int whale_fib(int n){ return n < 2 ? n : whale_fib(n-1) + whale_fib(n-2); }\n");
    CHECK(rc >= 0);
    if (rc < 0) {
        tcc_delete(s);
        return;
    }
    rc = tcc_relocate(s, TCC_RELOCATE_AUTO);
    CHECK(rc >= 0);
    if (rc < 0) {
        tcc_delete(s);
        return;
    }

    add = (int (*)(int, int))tcc_get_symbol(s, "whale_add");
    fib = (int (*)(int))tcc_get_symbol(s, "whale_fib");
    next = (int (*)(void))tcc_get_symbol(s, "whale_next");
    CHECK(next != NULL);
    if (next) {
        CHECK(next() == 13);
        CHECK(next() == 14);
    }
    CHECK(add != NULL);
    CHECK(fib != NULL);
    if (add)
        CHECK(add(2, 3) == 5);
    if (fib)
        CHECK(fib(20) == 6765);

    tcc_delete(s);
}

/* ---- custom token stream driving TinyCC's own parser, no C source involved. */
extern void *JS_WhaleTokCompileAdd2(void);

static void check_ir_direct(void)
{
    double (*add2)(double, double);

    /* no runtime directory at all: the probe's code is self-contained and every
       external the JIT emits is a host symbol */
    add2 = (double (*)(double, double))JS_WhaleTokCompileAdd2();

    printf("  [tok] token-stream compile: %s\n", add2 ? "compiled" : "NULL");
    if (add2) {
        double r = add2(2.5, 4.0);
        printf("        result = %.2f (expected 6.50)\n", r);
        CHECK(r == 6.5);
    }
}

/* ---- x86-64 direct emitter probe (route B skeleton): raw addsd bytes.
   The emitter itself is Windows/x64-only, so the probe only exists there. */
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
extern void *JS_WhaleX64ProbeAdd2(void);

static void check_x64_probe(void)
{
    double (*add2)(double, double) = (double (*)(double, double))JS_WhaleX64ProbeAdd2();

    printf("  [x64] direct emit: %s\n", add2 ? "committed" : "NULL");
    if (add2) {
        double r = add2(2.5, 4.0);
        printf("        result = %.2f (expected 6.50)\n", r);
        CHECK(r == 6.5);
    }
}
#else
static void check_x64_probe(void)
{
    printf("  [x64] direct emit: skipped (x86-64 only)\n");
}
#endif

/* ---- a >4KB stack frame through libtcc, with no JS in the loop.

   This locks the prologue contract in gfunc_epilog (x86_64-gen.c): for a frame
   of a page or more TinyCC emits

       push %rbp; mov %rsp,%rbp; mov $size,%eax; call __chkstk; sub %rax,%rsp

   and __chkstk is only the probe - it walks the pages so a guard-page hit is a
   real stack overflow, and it returns with rax unchanged. It does not build the
   frame. The regression that motivated this test emitted the probe call alone
   and left rbp on the caller's frame, and no answer-only test could see it:
   writing a local and reading it back still answers correctly when both land in
   the same wrong place. Hence three checks - the callee's answer, the caller's
   own locals surviving the call (a frame aimed at the wrong rbp lands on them),
   and, on Windows x64, the probe actually being entered, which is what proves
   the >4KB path was taken rather than the plain `sub rsp`.

   The probe below is a second implementation on purpose: reusing the engine's
   whale_jit_chkstk would let both sides drift together to "the probe builds the
   frame" and still pass. */
#define BIG_FRAME_SRC                                                         \
    "double whale_big(double seed, int n)\n"                                 \
    "{\n"                                                                    \
    "    double buf[600];\n" /* 4800 bytes: the frame is over a page */       \
    "    double s = 0;\n"                                                    \
    "    int i;\n"                                                           \
    "    for (i = 0; i < 600; i++) buf[i] = seed * 1000 + i * 0.25;\n"        \
    "    for (i = 0; i < 600; i++) s += buf[i];\n"                           \
    "    return s + n;\n"                                                    \
    "}\n"

/* sum(i * 0.25, i < 600) = 44925; every partial sum is exact, so the compiled
   body may add them in any order. */
#define BIG_FRAME_SEED_SUM(seed) (((seed) * 1000.0) * 600.0 + 44925.0)

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
/* Probe-only __chkstk, the documented Windows ABI: rax holds the number of
   bytes to probe, every page of the range is touched, rax survives. Naked
   because a C prologue would clobber exactly the register the caller still
   needs. The counter is the test's own proof that the emitted prologue called
   it. */
static volatile long probe_calls;

__attribute__((naked)) static void whale_test_chkstk(void)
{
    __asm__ __volatile__(
        "incq probe_calls(%rip)\n\t"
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

static void check_big_frame(void)
{
#if defined(_WIN32) && !(defined(__x86_64__) || defined(_M_X64))
    /* The probed prologue needs __chkstk as an external symbol, and the engine
       registers one only on Windows x64 (whale_host_syms), so a frame of a
       page cannot be compiled on the other Windows targets today. */
    printf("  [frame] >4KB frame: skipped (no __chkstk on this target)\n");
#else
    TCCState *s;
    double (*fn)(double, int);
    double guard[16];
    volatile double sentinel = 1234.5;
    int i, rc;

    for (i = 0; i < 16; i++)
        guard[i] = (double)(i + 1);

    s = tcc_new();
    CHECK(s != NULL);
    if (!s)
        return;

    JS_WhaleTccNoStdLibs(s);
    tcc_set_output_type(s, TCC_OUTPUT_MEMORY);
#if defined(_WIN32)
    probe_calls = 0;
    tcc_add_symbol(s, "__chkstk", (const void *)(uintptr_t)&whale_test_chkstk);
#endif
    rc = tcc_compile_string(s, BIG_FRAME_SRC);
    CHECK(rc >= 0);
    if (rc >= 0)
        rc = tcc_relocate(s, TCC_RELOCATE_AUTO);
    CHECK(rc >= 0);
    fn = rc >= 0 ? (double (*)(double, int))tcc_get_symbol(s, "whale_big") : NULL;
    CHECK(fn != NULL);

    if (fn) {
        double r = fn(1.0, 7);

        CHECK(r == BIG_FRAME_SEED_SUM(1.0) + 7.0);
        if (r != BIG_FRAME_SEED_SUM(1.0) + 7.0)
            printf("  [frame] got %.3f want %.3f\n", r,
                   BIG_FRAME_SEED_SUM(1.0) + 7.0);

        r = fn(2.0, -3);
        CHECK(r == BIG_FRAME_SEED_SUM(2.0) - 3.0);

        /* The callee's frame is 4800 bytes below the caller's rbp; aiming it at
           the caller's rbp instead overwrites these. */
        for (i = 0; i < 16; i++)
            CHECK(guard[i] == (double)(i + 1));
        CHECK(sentinel == 1234.5);

#if defined(_WIN32)
        printf("  [frame] >4KB frame: probe entered %ld time(s)\n", probe_calls);
        /* Reaching this at all means the >4KB prologue ran; that it ran twice
           means both calls did. */
        CHECK(probe_calls >= 2);
        /* The prologue bytes themselves. An answer-only test cannot see a
           prologue that forgot to build the frame (both the local and its
           read-back land in the same wrong place), and the crash it causes
           looks like a random SEGV somewhere else. The contract:

               55 48 89 e5          push %rbp; mov %rsp,%rbp
               b8 <v: int32>        mov $v,%eax
               e8 <rel32>           call __chkstk
               48 29 c4             sub %rax,%rsp

           v is the frame size and must be 16-byte aligned: the SysV x64
           convention is rsp%16==8 at entry, push rbp makes it 0, and a
           misaligned sub would break every movaps in a callee. */
        {
            const unsigned char *p = (const unsigned char *)(uintptr_t)fn;
            unsigned v;

            CHECK(p[0] == 0x55 && p[1] == 0x48 && p[2] == 0x89 && p[3] == 0xe5);
            CHECK(p[4] == 0xb8);
            v = (unsigned)p[5] | ((unsigned)p[6] << 8) |
                ((unsigned)p[7] << 16) | ((unsigned)p[8] << 24);
            CHECK(v >= 4096);
            CHECK((v & 15u) == 0);
            CHECK(p[9] == 0xe8);
            CHECK(p[14] == 0x48 && p[15] == 0x29 && p[16] == 0xc4);
            if (!(p[0] == 0x55 && p[4] == 0xb8 && p[9] == 0xe8 &&
                  p[14] == 0x48 && p[15] == 0x29 && p[16] == 0xc4))
                printf("  [frame] prologue bytes: %02x %02x %02x %02x %02x ... %02x %02x %02x\n",
                       p[0], p[1], p[2], p[3], p[4], p[14], p[15], p[16]);
        }
#else
        printf("  [frame] >4KB frame: ok (plain sub rsp path)\n");
#endif
    }

    tcc_delete(s);
#endif
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    check_ir_direct();
    check_x64_probe();
    check_big_frame();

    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    JSWhaleJitStats st;
    double fib_off, loop_off, str_off, fib_lazy, loop_lazy, str_lazy;
    uint32_t req_before;

    CHECK(rt != NULL);
    CHECK(ctx != NULL);
    if (!ctx) {
        printf("whale api test: cannot create context\n");
        return 1;
    }

    /* 1. 默认模式 = LAZY */
    CHECK(JS_WhaleGetJitMode(ctx) == JS_JIT_LAZY);

    /* 2. 模式读写往返 */
    JS_WhaleSetJitMode(ctx, JS_JIT_OFF);
    CHECK(JS_WhaleGetJitMode(ctx) == JS_JIT_OFF);
    JS_WhaleSetJitMode(ctx, JS_JIT_AOT);
    CHECK(JS_WhaleGetJitMode(ctx) == JS_JIT_AOT);
    JS_WhaleSetJitMode(ctx, JS_JIT_LAZY);
    CHECK(JS_WhaleGetJitMode(ctx) == JS_JIT_LAZY);

    /* 3. 统计初值为 0 */
    JS_WhaleGetJitStats(ctx, &st);
    CHECK(st.requests == 0 && st.compiled == 0 && st.failed == 0 && st.code_bytes == 0);

    /* 4. 统计可累加 */
    JS_WhaleNoteJitRequest(ctx);
    JS_WhaleNoteJitRequest(ctx);
    JS_WhaleNoteJitResult(ctx, 1, 128);
    JS_WhaleNoteJitResult(ctx, 0, 0);
    JS_WhaleGetJitStats(ctx, &st);
    CHECK(st.requests == 2);
    CHECK(st.compiled == 1);
    CHECK(st.failed == 1);
    CHECK(st.code_bytes == 128);

    /* 5. JIT=OFF：语义正确，且不产生 JIT 请求 */
    JS_WhaleSetJitMode(ctx, JS_JIT_OFF);
    JS_WhaleGetJitStats(ctx, &st);
    req_before = st.requests;
    fib_off = eval_number(ctx, SRC_FIB);
    loop_off = eval_number(ctx, SRC_LOOP);
    str_off = eval_number(ctx, SRC_STR);
    CHECK(fib_off == 6765.0);   /* fib(20) */
    CHECK(loop_off == 499500.0);
    CHECK(str_off == 7.0);      /* "ab1-2-3".length */
    JS_WhaleGetJitStats(ctx, &st);
    CHECK(st.requests == req_before);   /* OFF 下热点统计纹丝不动 */

    /* 6. JIT=LAZY：结果与 OFF 一致，且热点统计在涨（JIT 上线后这条是真正的回归检查） */
    JS_WhaleSetJitMode(ctx, JS_JIT_LAZY);
    JS_WhaleGetJitStats(ctx, &st);
    req_before = st.requests;
    fib_lazy = eval_number(ctx, SRC_FIB);
    loop_lazy = eval_number(ctx, SRC_LOOP);
    str_lazy = eval_number(ctx, SRC_STR);
    CHECK(fib_lazy == fib_off);
    CHECK(loop_lazy == loop_off);
    CHECK(str_lazy == str_off);
    JS_WhaleGetJitStats(ctx, &st);
    CHECK(st.requests > req_before);

    /* 7. NULL 入参不得崩 */
    JS_WhaleSetJitMode(NULL, JS_JIT_OFF);
    JS_WhaleGetJitStats(NULL, &st);
    CHECK(JS_WhaleGetJitMode(NULL) == JS_JIT_OFF);
    JS_WhaleNoteJitRequest(NULL);
    JS_WhaleNoteJitResult(NULL, 1, 1);

    /* 8. TCC 后端可用（JIT 地基） */
    /* 9. JIT: a hot non-recursive function must actually get compiled */
    JS_WhaleSetJitMode(ctx, JS_JIT_LAZY);
    {
        double v;
        clock_t t0;
        double ms;

        t0 = clock();
        v = eval_number(ctx,
            "function fibi(n){var a=0,b=1;for(var i=0;i<n;i++){var t=a+b;a=b;b=t;}return a;}"
            "var acc=0; for (var k=0;k<400;k++) acc=fibi(30); acc");
        ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
        CHECK(v == 832040.0);
        JS_WhaleGetJitStats(ctx, &st);
        CHECK(st.compiled >= 1);
        printf("  [tcc] 400x fibi(30) = %.0f ms\n", ms);
    }

    /* 9b. A void function must be compiled, not merely correct. `return;` used
       to fall through to the per-instruction step path, which classifies every
       return as control flow and refuses the whole function - so the most
       common callback shape in front-end code (empty handler, `() => {}`,
       `function (err) { if (err) return; ... }`) never compiled at all. The
       result was right either way, which is exactly why it went unnoticed;
       only the compiled counter shows it. */
    {
        double v;

        JS_WhaleGetJitStats(ctx, &st);
        {
            uint32_t compiled_before = st.compiled;

            v = eval_number(ctx,
                "function v0(){} function v1(){return;} function v2(){return undefined;}"
                "function v3(x){ if (x>0) return; return 7; }"
                "var n=0; for (var k=0;k<400;k++){ v0(); v1(); v2(); n += (v3(k-200)===undefined)?1:0; } n");
            /* v3 returns undefined for x>0, i.e. k=201..399: 199 calls. */
            CHECK(v == 199.0);
            JS_WhaleGetJitStats(ctx, &st);
            /* All four are straight-line or single-branch bodies with no
               objects, so each must reach the compiled state. */
            CHECK(st.compiled >= compiled_before + 4);
            printf("  [void] compiled %u function(s)\n",
                   st.compiled - compiled_before);
        }
    }

    /* 9c. A branch that is itself a jump target must still get its label.
       `if (a) ...; else if (c) ...` makes the second branch the destination of
       the first, and the emitter fuses `<cmp>; if` into one `if (..) goto` -
       consuming the branch instruction. Before the fuse checked the span, the
       label at that position was never defined and TinyCC rejected the whole
       unit ("label used but not defined"), so the function silently ran on the
       interpreter. The answer was right either way; only the compiled counter
       shows it. Measured on Vite: 94,973 stderr lines before the fix, 0 after. */
    {
        double v;

        JS_WhaleGetJitStats(ctx, &st);
        {
            uint32_t compiled_before = st.compiled;

            v = eval_number(ctx,
                "function ws(c){"
                "  if (c === 32) return true;"
                "  if (c >= 9 && c <= 13) return true;"
                "  if (c < 160) return false;"
                "  if (c === 160) return true;"
                "  if (c === 5760) return true;"
                "  if (c >= 8192 && c <= 8202) return true;"
                "  if (c === 8232) return true;"
                "  if (c === 8233) return true;"
                "  return false;"
                "}"
                "var n=0; for (var k=0;k<400;k++) if (ws(k % 300)) n++; n");
            CHECK(v == 13.0);
            JS_WhaleGetJitStats(ctx, &st);
            /* ws must compile. The script's own top-level wrapper is not a
               normal function and is refused for an unrelated reason, so the
               count is "at least one", not "no failures". */
            CHECK(st.compiled > compiled_before);
            printf("  [fuse] compiled %u function(s)\n",
                   st.compiled - compiled_before);
        }
    }

    /* 9d. The lexical/comma round (WhaleNode's
       doc-internal/whalejs-jit-lexical-and-comma.md). Three shapes that each
       used to keep the whole function in the interpreter, and whose answers
       were right either way - so only the compiled counter shows the fix:

         - `let`/`const`: OP_set_loc_uninitialized had no arm, so *every*
           ES2015+ function bailed on its first bytecode instruction.
         - a five-parameter wrapper: closure_var_count > 4 refused every
           CommonJS module body outright.
         - a loop over a plain object with two element writes: the fclosure
           elision advanced the position twice and the heap was corrupted.

       Run each in its own script so the counters attribute cleanly. */
    {
        static const struct {
            const char *name;
            const char *src;
            double want;
        } cases[] = {
            { "const", "function fConst(n){ const k=2; var s=0; for (var i=0;i<n;i++) s+=i*k; return s; }"
                       "fConst(60)",
                       3540.0 },
            { "let", "function fLet(n){ let s=0; for (let i=0;i<n;i++) s+=i; return s; }"
                     "fLet(60)",
                     1770.0 },
            { "try", "function fTry(n){ var s=0; for (var i=0;i<n;i++){ try { s+=i; } catch(e) { s-=1; } } return s; }"
                     "fTry(60)",
                     1770.0 },
            /* NOT here: `var m={}; m[0]=1; m[1]=2; function c(){} ... c(k,1)`
               in one body. It answers correctly but still runs interpreted -
               the object's slot type meets the call's argument type at the
               loop head and the merge refuses. Pre-existing, unrelated to the
               lexical/comma round, and tracked in notes <157>. */
            { NULL, NULL, 0 }
        };
        int ci;

        for (ci = 0; cases[ci].name; ci++) {
            uint32_t compiled_before;
            double v;

            JS_WhaleGetJitStats(ctx, &st);
            compiled_before = st.compiled;
            /* One call only: the counter has to come from the compile this
               script triggers, not from a hot loop elsewhere in the test. */
            v = eval_number(ctx, cases[ci].src);
            if (v != cases[ci].want)
                printf("  [%s] got %.0f want %.0f\n", cases[ci].name, v,
                       cases[ci].want);
            CHECK(v == cases[ci].want);
            JS_WhaleGetJitStats(ctx, &st);
            /* The named function must be compiled, not merely correct. Each
               case's script also has a top-level wrapper, which is not a normal
               function and is refused for an unrelated reason - so this is
               "at least one", and the interpreter answers would be right too. */
            CHECK(st.compiled > compiled_before);
            printf("  [%s] compiled %u function(s)\n", cases[ci].name,
                   st.compiled - compiled_before);
        }
    }

    /* 10. gcc backend: compile one marked function through gcc -c, linked
       in-process by TinyCC itself (no .dll, no LoadLibrary). Needs a MinGW
       gcc; the driver comes from WHALE_TEST_GCC or the well-known install
       path, and the test is skipped when neither exists. */
    {
        const char *gcc = getenv("WHALE_TEST_GCC");
        char gcc_path[512];
        FILE *probe;
        JSValue global, fn;
        uint32_t compiled_before;
        double v;

        if (!gcc || !*gcc) {
            snprintf(gcc_path, sizeof(gcc_path),
                     "C:/Program Files/mingw64/bin/gcc.exe");
            probe = fopen(gcc_path, "rb");
            if (probe)
                fclose(probe);
            else
                gcc_path[0] = '\0';
            gcc = gcc_path[0] ? gcc_path : NULL;
        }
        if (gcc) {
            clock_t t0;
            double ms;

            JS_WhaleSetJitCc(gcc, NULL);
            eval_number(ctx,
                "function fibg(n){var a=0,b=1;for(var i=0;i<n;i++){var t=a+b;a=b;b=t;}return a;} 0");
            global = JS_GetGlobalObject(ctx);
            fn = JS_GetPropertyStr(ctx, global, "fibg");
            JS_WhaleSetJitCcForFunction(ctx, fn);
            JS_FreeValue(ctx, fn);
            JS_FreeValue(ctx, global);
            JS_WhaleGetJitStats(ctx, &st);
            compiled_before = st.compiled;
            t0 = clock();
            v = eval_number(ctx,
                "var accg=0; for (var k=0;k<400;k++) accg=fibg(30); accg");
            ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
            CHECK(v == 832040.0);
            JS_WhaleGetJitStats(ctx, &st);
            CHECK(st.compiled > compiled_before);
            /* informational only: same shape as §9's fibi, for the notes */
            printf("  [gcc] 400x fibg(30) = %.0f ms (incl. one gcc compile)\n", ms);
            t0 = clock();
            v = eval_number(ctx,
                "var accg2=0; for (var k=0;k<400;k++) accg2=fibg(30); accg2");
            ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
            CHECK(v == 832040.0);
            printf("  [gcc] 400x fibg(30) again = %.0f ms (compiled code only)\n", ms);
            JS_WhaleSetJitCc(NULL, NULL);
        } else {
            printf("  [gcc] no driver found, skipped\n");
        }
    }

    /* Direct eval needs the interpreter's scope. It must not reach a
       failing TinyCC compile, including when loaded from an artifact. */
    for (int load = 0; load < 2; load++) {
        const char *src =
            "(function live(n) { let v = n; eval('v += 2'); return v; })";
        JSValue code = JS_Eval(ctx, src, strlen(src), "<eval-frame>",
                               JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
        if (load) {
            size_t size;
            uint8_t *data = JS_WriteObject(ctx, &size, code, JS_WRITE_OBJ_BYTECODE);
            JS_FreeValue(ctx, code);
            CHECK(data != NULL);
            if (!data)
                break;
            code = JS_ReadObject(ctx, data, size, JS_READ_OBJ_BYTECODE);
            js_free(ctx, data);
        }
        JSValue fn = JS_EvalFunction(ctx, code);
        int before = JS_WhaleJitFailureCount();
        CHECK(JS_IsFunction(ctx, fn));
        for (int i = 0; i < 150; i++) {
            JSValue arg = JS_NewInt32(ctx, i);
            JSValue value = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
            int32_t got;
            CHECK(JS_IsNumber(value) && JS_ToInt32(ctx, &got, value) == 0 &&
                  got == i + 2);
            JS_FreeValue(ctx, value);
        }
        JS_FreeValue(ctx, fn);
        CHECK(JS_WhaleJitFailureCount() == before);
    }
    check_tcc_backend();

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    if (failures) {
        printf("whale api test: %d FAILED\n", failures);
        return 1;
    }
    printf("whale api test: ok\n");
    return 0;
}
