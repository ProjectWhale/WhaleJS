/* Each offline compiler owns its parser, backend and symbol tables.
   Keep even the WhaleJS-specific backend helpers private to this TU. */
#include "../whale_dbg.h"
#include <stdatomic.h>
#include <stdio.h>
#include <limits.h>

#define WHALE_TCC_AOT 1
#define PUB_FUNC static
#define LIBTCCAPI static
static void JS_WhaleDumpCode(FILE *f);
static void JS_WhalePinEnter(void);
static void JS_WhalePinLeave(void);
static void JS_WhalePinInvalidate(void);
static int JS_WhalePinLive(int reg);
static void JS_WhalePinDrop(int reg);
#ifdef TCC_TARGET_X86_64
static void JS_WhaleXmmSave(int reg);
static void JS_WhaleXmmSpill(int reg);
#endif
#include "libtcc.c"

/* TinyCC has file-scope parser state. Serialize calls per target while
   leaving the engine JIT and all other targets independent. */
static atomic_flag whale_compiler_busy = ATOMIC_FLAG_INIT;

static TCCState *whale_offline_begin(void)
{
    while (atomic_flag_test_and_set_explicit(&whale_compiler_busy, memory_order_acquire))
        continue;
    TCCState *s = tcc_new();
    if (!s) {
        atomic_flag_clear_explicit(&whale_compiler_busy, memory_order_release);
        return NULL;
    }
    s->nostdinc = s->nostdlib = s->nocommon = 1;
    s->filetype = AFF_TYPE_C;
    tcc_define_symbol(s, "WHALE_AOT_NO_MAIN", "1");
    return s;
}

static void whale_offline_end(TCCState *s)
{
    tcc_delete(s);
    atomic_flag_clear_explicit(&whale_compiler_busy, memory_order_release);
}
