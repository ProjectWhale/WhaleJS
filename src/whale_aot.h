/* Optional offline compiler and runtime. Link whalejs-aot before whalejs. */
#ifndef WHALE_AOT_H
#define WHALE_AOT_H
#include <stdio.h>
#include "whalejs.h"

typedef struct JSWhaleAOTEntry {
    unsigned index;
    int argc;
    double (*run)(double *args, int *deopt);
    int (*safe)(void *frame);
} JSWhaleAOTEntry;

typedef struct JSWhaleAOTUnit {
    const char *name;  /* module name, or NULL for a global script */
    const unsigned char *data;
    unsigned size;
    const JSWhaleAOTEntry *entries;
    unsigned count;
} JSWhaleAOTUnit;

typedef struct JSWhaleAOTStats {
    unsigned units, numeric, conservative, interpreted;
} JSWhaleAOTStats;

/* Return the number of optimized numeric leaves, or -1 with an exception.
   Inputs are borrowed. For a graph, pass the entry first and then the
   named compile-only modules in any order. stats may be NULL. */
int JS_WhaleAOTEmitProgram(JSContext *ctx, const JSValue *compiled, unsigned count,
                           FILE *c, FILE *h, JSWhaleAOTStats *stats);
int JS_WhaleAOTEmit(JSContext *ctx, JSValueConst compiled, FILE *c, FILE *h);
/* Trusted entries, in depth-first constant pool order, starting at root 0.
   The functions must outlive the JS context. */
int JS_WhaleAOTBind(JSContext *ctx, JSValueConst compiled,
                    const JSWhaleAOTEntry *entries, unsigned count);
int JS_WhaleAOTRun(const unsigned char *data, unsigned size,
                   const JSWhaleAOTEntry *entries, unsigned count,
                   int argc, char **argv);
int JS_WhaleAOTRunProgram(const JSWhaleAOTUnit *units, unsigned count,
                          int argc, char **argv);
#endif
