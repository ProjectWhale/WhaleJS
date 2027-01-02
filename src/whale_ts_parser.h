/* Private interface between QuickJS and the optional in-process checker.
   The engine never needs to link against whalejs-ts. All pointers refer to
   the immutable input of this parse only. */
#ifndef WHALE_TS_PARSER_H
#define WHALE_TS_PARSER_H

#include "quickjs.h"

typedef enum {
    WTS_ALIAS, WTS_CLASS, WTS_FIELD, WTS_METHOD, WTS_END_CLASS,
    WTS_FUNCTION, WTS_EXPRESSION_FUNCTION, WTS_PARAMETER, WTS_PATTERN,
    WTS_RESULT, WTS_RETURN, WTS_END_FUNCTION,
    WTS_CONST, WTS_VARIABLE, WTS_EXPRESSION, WTS_LEAVE_SCOPE, WTS_MODULE
} WhaleTypeEvent;

typedef struct {
    void *opaque;
    /* Optional start of the binding or expression, current token, lexical
       scope. Advance *end only to consume a type or a type-only declaration. */
    int (*visit)(void *opaque, WhaleTypeEvent event, const char *start,
                 const char **end, int scope);
} WhaleTypeParser;

JS_EXTERN int JS_WhaleParseTypes(JSContext *ctx, const char *input, size_t len,
                                 const WhaleTypeParser *parser, int eval_type);

#endif
