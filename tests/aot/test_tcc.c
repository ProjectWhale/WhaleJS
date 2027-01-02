/* Standalone upstream TinyCC regression probes. No C lexer in the JIT. */
#include "whale_dbg.h"
#include "libtcc.c"

static int failures;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                       \
        }                                                                     \
    } while (0)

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
    s->nostdlib = 1;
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

    s->nostdlib = 1;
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
    check_big_frame();
    check_tcc_backend();
    return failures != 0;
}
