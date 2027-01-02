/* Optional TypeScript frontend. Link whalejs-ts and the WhaleJS engine. */
#ifndef WHALE_TS_H
#define WHALE_TS_H

#include "whalejs.h"

typedef struct JSWhaleTSResult {
    const char *js;
    size_t len;
    JSWhaleTypeHint *hints;
    size_t count;
    JSWhaleLocalType *locals;
    size_t local_count;
    size_t implicit_any_count; /* unannotated parameters in built-in mode */
} JSWhaleTSResult;

/* All entry points take an unused result. Success: 0, owned by ctx until
   JS_WhaleTSFree. Failure: -1, pending exception and an empty result. */
int JS_WhaleTSRead(JSContext *ctx, const char *json, size_t len,
                   JSWhaleTSResult *out);

/* QuickJS script grammar with built-in C11 type parsing. Checks known
   primitives, object shapes, interfaces, simple classes and functions.
   Unsupported types fail explicitly. Source need not be NUL terminated.
   File paths are UTF-8. */
int JS_WhaleTSCompileSimple(JSContext *ctx, const char *source, size_t len,
                            JSWhaleTSResult *out);
int JS_WhaleTSCompileSimpleFile(JSContext *ctx, const char *path,
                                JSWhaleTSResult *out);

/* Compile without executing, with both argument and local type information.
   Return an owned script/module or JS_EXCEPTION. The input is borrowed.
   eval_type is JS_EVAL_TYPE_GLOBAL or JS_EVAL_TYPE_MODULE. */
JSValue JS_WhaleTSCompileBytecode(JSContext *ctx, const JSWhaleTSResult *ts,
                                   const char *filename, int eval_type);
JSValue JS_WhaleTSParseSimple(JSContext *ctx, const char *source, size_t len,
                              const char *filename);

/* Invoke Node synchronously. Paths are UTF-8. A NULL bridge selects
   tools/whale_ts.cjs relative to the current working directory. */
int JS_WhaleTSCompileFile(JSContext *ctx, const char *path, const char *bridge,
                          JSWhaleTSResult *out);

void JS_WhaleTSFree(JSContext *ctx, JSWhaleTSResult *out);

#endif /* WHALE_TS_H */
