/* Optional TypeScript frontend. Link whalejs-ts and the WhaleJS engine. */
#ifndef WHALE_TS_H
#define WHALE_TS_H

#include "whalejs.h"

typedef struct JSWhaleTSResult {
    const char *js;
    size_t len;
    JSWhaleTypeHint *hints;
    size_t count;
} JSWhaleTSResult;

/* All entry points take an unused result. Success: 0, owned by ctx until
   JS_WhaleTSFree. Failure: -1, pending exception and an empty result. */
int JS_WhaleTSRead(JSContext *ctx, const char *json, size_t len,
                   JSWhaleTSResult *out);

/* Built-in C11 subset, with no external compiler or subprocess. Checks
   primitive aliases, variable initializers, named functions and calls.
   Unsupported syntax fails explicitly. Source need not be NUL terminated.
   File paths are UTF-8. */
int JS_WhaleTSCompileSimple(JSContext *ctx, const char *source, size_t len,
                            JSWhaleTSResult *out);
int JS_WhaleTSCompileSimpleFile(JSContext *ctx, const char *path,
                                JSWhaleTSResult *out);

/* Invoke Node synchronously. Paths are UTF-8. A NULL bridge selects
   tools/whale_ts.cjs relative to the current working directory. */
int JS_WhaleTSCompileFile(JSContext *ctx, const char *path, const char *bridge,
                          JSWhaleTSResult *out);

void JS_WhaleTSFree(JSContext *ctx, JSWhaleTSResult *out);

#endif /* WHALE_TS_H */
