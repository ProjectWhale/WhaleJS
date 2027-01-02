/* Private AOT interfaces. The caller owns the returned ET_REL bytes (free). */
#ifndef WHALE_TCC_OBJECT_H
#define WHALE_TCC_OBJECT_H
#include <stddef.h>

int JS_WhaleTccObjectX86_64(const char *source, unsigned char **out, size_t *size);
int JS_WhaleTccObjectARM64(const char *source, unsigned char **out, size_t *size);
int JS_WhaleTccObjectI386PE(const char *source, unsigned char **out, size_t *size);
#endif
