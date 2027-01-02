/* Optional offline compiler and runtime. Link whalejs-aot on its own. */
#ifndef WHALE_AOT_H
#define WHALE_AOT_H
#include <stdio.h>
#include "whalejs.h"

/* Keep the SDK and header-free generated C on the same ABI. The emitter
   stringifies these exact declarations, leaving pointer widths and layout
   to the target compiler. A NULL unit name denotes a global script. */
#define JS_WHALE_AOT_ABI(DECL)                                               \
    DECL(typedef struct JSWhaleAOTEntry {                                   \
        unsigned index;                                                     \
        int argc;                                                           \
        double (*run)(double *args, int *deopt);                            \
        int (*safe)(void *frame);                                           \
        unsigned self_guard; /* global offset + 1, ~closure slot, or 0 */    \
    } JSWhaleAOTEntry;)                                                     \
    DECL(typedef struct JSWhaleAOTUnit {                                    \
        const char *name;                                                   \
        const unsigned char *data;                                          \
        unsigned size;                                                      \
        const JSWhaleAOTEntry *entries;                                     \
        unsigned count;                                                     \
    } JSWhaleAOTUnit;)                                                      \
    DECL(int JS_WhaleAOTRunProgram(const JSWhaleAOTUnit *units,              \
                                   unsigned count, int argc, char **argv);)

#define JS_WHALE_AOT_DECLARE(decl) decl
JS_WHALE_AOT_ABI(JS_WHALE_AOT_DECLARE)
#undef JS_WHALE_AOT_DECLARE
#ifndef JS_WHALE_AOT_EMITTER
#undef JS_WHALE_AOT_ABI
#endif

typedef struct JSWhaleAOTStats {
    unsigned units, numeric, conservative, interpreted;
} JSWhaleAOTStats;

/* Return the number of optimized numeric leaves, or -1 with an exception.
   Inputs are borrowed. For a graph, pass the entry first and then the
   named compile-only modules in any order. stats may be NULL. */
int JS_WhaleAOTEmitProgram(JSContext *ctx, const JSValue *compiled, unsigned count,
                           FILE *c, FILE *h, JSWhaleAOTStats *stats);
int JS_WhaleAOTEmit(JSContext *ctx, JSValueConst compiled, FILE *c, FILE *h);
/* As above, with two NUL-terminated in-memory outputs. Release each with
   free(). No streams, compiler processes or runtime files are required. */
int JS_WhaleAOTEmitBuffer(JSContext *ctx, const JSValue *compiled, unsigned count,
                          char **c, char **h, JSWhaleAOTStats *stats);
/* Compile trusted, header-free source. NULL target produces a native
   executable on bundled hosts. "x86_64", "arm64" and "i386-pe" produce
   relocatable objects. Returns 0 and a buffer owned by the caller (free),
   or -1 and no image. Serialize calls into the offline TinyCC backends. */
int JS_WhaleAOTBuild(const char *source, const char *target,
                     unsigned char **image, size_t *size);
/* Trusted entries, in depth-first constant pool order, starting at root 0.
   The functions must outlive the JS context. */
int JS_WhaleAOTBind(JSContext *ctx, JSValueConst compiled,
                    const JSWhaleAOTEntry *entries, unsigned count);
int JS_WhaleAOTRun(const unsigned char *data, unsigned size,
                   const JSWhaleAOTEntry *entries, unsigned count,
                   int argc, char **argv);
#endif
