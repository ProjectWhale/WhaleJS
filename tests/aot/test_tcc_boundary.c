/* This program links the AOT compiler alone, including on JIT-off hosts. */
#include "whale_link.h"
#include "tcc/whale_tcc_object.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char text[WHALE_LINK_SIZE];
static WhaleLinkData data;

static int compile(const char *source)
{
    static const WhaleLinkSymbol symbols[] = { { NULL, 0 } };
    memset(&data, 0, sizeof(data));
    return JS_WhaleLinkImage(source, symbols, 0x10000000,
                             0x10000000 + WHALE_LINK_SIZE, text, &data);
}

static int check_object(int (*emit)(const char *, unsigned char **, size_t *),
                        int bits, int machine)
{
    const char *source =
        "#ifndef WHALE_AOT_NO_MAIN\n#error missing object define\n#endif\n"
        "extern int host(int n); int whale_program(void) { return host(42); }";
    unsigned char *bytes;
    size_t size;
    for (int i = 0; i < 2; ++i) {
        if (emit(source, &bytes, &size))
            return -1;
        int ok = size > 64 && !memcmp(bytes, "\177ELF", 4) &&
                 bytes[4] == bits && bytes[5] == 1 && bytes[16] == 1 &&
                 bytes[17] == 0 && bytes[18] == machine && bytes[19] == 0;
        free(bytes);
        if (!ok || !emit("int broken = ;", &bytes, &size) || bytes || size)
            return -1;
    }
    return 0;
}

int main(void)
{
    const char *good =
        "#ifndef WHALE_AOT_NO_MAIN\n#error missing image define\n#endif\n"
        "static int n = 7; int whale_program(void) { return ++n; }";
    if (compile(good) || !data.used || data.entry >= WHALE_LINK_SIZE)
        return 1;
    if (!compile("int whale_program(void) { return ; broken + }"))
        return 2;
    if (!compile("int other(void) { return 1; }"))
        return 3;
    if (compile(good) || !data.used || data.entry >= WHALE_LINK_SIZE)
        return 4;
    if (check_object(JS_WhaleTccObjectX86_64, 2, 62) ||
        check_object(JS_WhaleTccObjectARM64, 2, 183) ||
        check_object(JS_WhaleTccObjectI386PE, 1, 3))
        return 5;
    puts("TinyCC independent image and object compilers passed");
    return 0;
}
