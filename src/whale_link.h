/* Private interface between the native template and the bundled TinyCC. */
#ifndef WHALE_LINK_H
#define WHALE_LINK_H
#include <stdint.h>

#define WHALE_LINK_SIZE (4 * 1024 * 1024)

typedef struct {
    const char *name;
    uintptr_t address;
} WhaleLinkSymbol;

typedef struct {
    char tag[16];
    volatile uint32_t ready;
    uint32_t entry, used, fixups;
    uint32_t unwind, unwind_size;
    _Alignas(16) unsigned char bytes[WHALE_LINK_SIZE];
} WhaleLinkData;

int JS_WhaleLinkImage(const char *source, const WhaleLinkSymbol *symbols,
                      uintptr_t text_addr, uintptr_t data_addr,
                      unsigned char *text, WhaleLinkData *data);
#endif
