/* The runtime template is also the offline host linker. Its two application
   sections are part of the OS image and retain their normal RX/RW mappings. */
#include "whale_link.h"
#include "whale_aot.h"
#include "whale_native.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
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

/* Both regions have a unique initializer followed by zeros. Compare the
   whole reserved span so a diagnostic string cannot masquerade as a slot.
   This works even after stripping the template's symbol table. */
static void *region(unsigned char *image, size_t size, const void *pattern, size_t n)
{
    const unsigned char *bytes = pattern;
    while (size >= n) {
        unsigned char *p = memchr(image, bytes[0], size - n + 1);
        if (!p || !memcmp(p, bytes, n))
            return p;
        size -= (size_t)(p - image) + 1;
        image = p + 1;
    }
    return NULL;
}

static int link_program(const char *tool, const char *source, const char *output)
{
    FILE *in = fopen(tool, "rb"), *out;
    unsigned char *image = NULL, *text;
    WhaleLinkData *data;
    long size;
    int error = 1;
    if (!in || fseek(in, 0, SEEK_END) || (size = ftell(in)) <= 0 ||
        fseek(in, 0, SEEK_SET) || !(image = malloc(size)) ||
        fread(image, 1, size, in) != (size_t)size) {
        fprintf(stderr, "whale-link: cannot read runtime template %s\n", tool);
        goto done;
    }
    text = region(image, size, app_text, sizeof(app_text));
    data = region(image, size, &app_data, sizeof(app_data));
    if (!text || !data) {
        fprintf(stderr, "whale-link: missing native program sections\n");
        goto done;
    }
    if (JS_WhaleLinkImage(source, symbols, (uintptr_t)app_text,
                          (uintptr_t)app_data.bytes, text, data))
        goto done;
    data->ready = 1;
    out = fopen(output, "wb");
    if (out) {
        error = fwrite(image, 1, size, out) != (size_t)size;
#ifndef _WIN32
        struct stat st;
        if (fstat(fileno(out), &st) ||
            fchmod(fileno(out), (st.st_mode & 0666) | ((st.st_mode & 0444) >> 2)))
            error = 1;
#endif
        if (fclose(out))
            error = 1;
    }
    if (error)
        fprintf(stderr, "whale-link: cannot write executable %s\n", output);
done:
    if (in)
        fclose(in);
    free(image);
    return error;
}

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
    if (argc != 3) {
        fprintf(stderr, "usage: whale-link generated.c output\n");
        return 1;
    }
    return link_program(argv[0], argv[1], argv[2]);
}
