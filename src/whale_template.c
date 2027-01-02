/* Runtime-only PE/ELF template. No compiler, JIT or external template file
   is needed at application startup. */
#include "whale_link.h"
#include "whale_aot.h"
#include "whale_native.h"
#include <stddef.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* Reserve bytes in the compiler's actual code section. Merely assigning a
   C array a .text section name leaves it non-executable under LLVM-MinGW. */
#define STR_INNER(x) #x
#define STR(x) STR_INNER(x)
__asm__(".text\n.p2align 4\n.globl app_text\napp_text:\n"
        ".ascii \"WhaleJS-AOT:RX\"\n.space " STR(WHALE_LINK_SIZE) " - (. - app_text)\n");
extern const unsigned char app_text[WHALE_LINK_SIZE];
#undef STR
#undef STR_INNER
static WhaleLinkData app_data = { .tag = "WhaleJS-AOT:RW" };

extern unsigned whale_safe_position(void *);
extern int whale_safe_invalid(void *);
#define DEF(id, size, pop, push, fmt) \
    extern int whale_op_##id(void *, unsigned, unsigned, unsigned);
#define def(id, size, pop, push, fmt)
#include "quickjs-opcode.h"
#undef def
#undef DEF

/* Bind libc calls to functions inside this image. A pointer obtained directly
   from an imported library could move independently at the next launch. */
static void *app_memset(void *p, int c, size_t n) { return memset(p, c, n); }
static void *app_memcpy(void *p, const void *s, size_t n) { return memcpy(p, s, n); }
static void *app_memmove(void *p, const void *s, size_t n) { return memmove(p, s, n); }
static double app_fmod(double x, double y) { return fmod(x, y); }
#ifdef _WIN32
#ifdef __x86_64__
extern void ___chkstk_ms(void);
#else
extern void __chkstk(void);
#endif
#endif

#define HOST(name) { #name, (uintptr_t)&name },
static const WhaleLinkSymbol symbols[] = {
    HOST(JS_WhaleAOTRunProgram)
    HOST(whale_safe_position)
    HOST(whale_safe_invalid)
#define API(ret, name, args) HOST(name)
    WHALE_NATIVE_API(API)
#undef API
    /* OP_invalid is never emitted and has no operation of its own. */
#define whale_op_invalid whale_safe_invalid
#define DEF(id, size, pop, push, fmt) HOST(whale_op_##id)
#define def(id, size, pop, push, fmt)
#include "quickjs-opcode.h"
#undef def
#undef DEF
#undef whale_op_invalid
    { "memset", (uintptr_t)app_memset },
    { "memcpy", (uintptr_t)app_memcpy },
    { "memmove", (uintptr_t)app_memmove },
    { "fmod", (uintptr_t)app_fmod },
#ifdef _WIN32
#ifdef __x86_64__
    { "__chkstk", (uintptr_t)___chkstk_ms },
#else
    { "__chkstk", (uintptr_t)__chkstk },
#endif
#endif
    { NULL, 0 }
};
#undef HOST

static int run_program(int argc, char **argv)
{
    typedef int (*Entry)(int, char **);
    /* The linker supplies the header and relocation records after the
       template itself was compiled, including in whole-program builds. */
    static WhaleLinkData *volatile mapped = &app_data;
    WhaleLinkData *data = mapped;
    uintptr_t base = (uintptr_t)app_text;
    /* Only address initializers in writable storage need the ASLR bias.
       All instruction relocations are PC-relative and complete on disk. */
    for (uint32_t i = 0; i < data->fixups; i++) {
        uint32_t off;
        uintptr_t value;
        memcpy(&off, data->bytes + WHALE_LINK_SIZE - (i + 1) * sizeof(off), sizeof(off));
        memcpy(&value, data->bytes + off, sizeof(value));
        value += base;
        memcpy(data->bytes + off, &value, sizeof(value));
    }
#ifdef _WIN32
    if (data->unwind_size &&
        !RtlAddFunctionTable((PRUNTIME_FUNCTION)(data->bytes + data->unwind),
                             data->unwind_size / sizeof(RUNTIME_FUNCTION), base))
        return 1;
#endif
    return ((Entry)(base + data->entry))(argc, argv);
}

int main(int argc, char **argv)
{
    if (app_data.ready)
        return run_program(argc, argv);
    if (argc != 2 || strcmp(argv[1], "--describe"))
        return 1;
    /* Keep page offsets (ARM64 ADRP) but never embed ASLR addresses from
       the build process. All function pointers refer into this image. */
    uintptr_t bias = ((uintptr_t)app_text & ~(uintptr_t)4095) - 0x10000000;
    printf("%llu %llu %zu %zu %zu\n", (unsigned long long)((uintptr_t)app_text - bias),
           (unsigned long long)((uintptr_t)app_data.bytes - bias),
           sizeof(app_text), sizeof(app_data), offsetof(WhaleLinkData, bytes));
    for (const WhaleLinkSymbol *p = symbols; p->name; p++)
        printf("%s %llu\n", p->name, (unsigned long long)(p->address - bias));
    return ferror(stdout) != 0;
}
