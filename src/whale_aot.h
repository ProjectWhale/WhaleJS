/* Optional offline compiler and runtime. Link whalejs-aot before whalejs. */
#ifndef WHALE_AOT_H
#define WHALE_AOT_H
#include <stdio.h>
#include "whalejs.h"

typedef struct JSWhaleAOTEntry {
    unsigned index;
    int argc;
    double (*run)(double *args, int *deopt);
} JSWhaleAOTEntry;

/* Emit a self-contained translation unit, without evaluating the script.
   Returns the number of native leaves, or -1 with a pending exception. */
int JS_WhaleAOTEmit(JSContext *ctx, JSValueConst compiled, FILE *c, FILE *h);
/* Trusted entries, in depth-first constant pool order, excluding the root.
   The functions must outlive the JS context. */
int JS_WhaleAOTBind(JSContext *ctx, JSValueConst compiled,
                    const JSWhaleAOTEntry *entries, unsigned count);
int JS_WhaleAOTRun(const unsigned char *data, unsigned size,
                   const JSWhaleAOTEntry *entries, unsigned count,
                   int argc, char **argv);
#endif
