/* In-process checker for small, strictly typed scripts. Parse the supported
   grammar rather than guessing whether a colon is a type annotation. The
   input stays immutable so bindings can point directly at their names. */
enum { TS_BINDINGS = 256, TS_PARAMS = 32, TS_DEPTH = 64 };
enum { TS_END, TS_WORD, TS_STRING, TS_NUMBER, TS_BIGINT, TS_PUNCT };
enum { TS_VALUE, TS_CONST_VALUE, TS_FUNCTION, TS_ALIAS };

typedef struct {
    const char *text;
    size_t size;
    int kind;
} TSToken;

typedef struct {
    TSToken name;
    int kind, type, signature;
} TSBinding;

typedef struct {
    JSContext *ctx;
    JSWhaleTSResult *out;
    const char *source, *cursor, *end;
    char *body;
    TSToken tok;
    int newline, count, scope;
    TSBinding bindings[TS_BINDINGS];
} TSParser;

static int simple_error(TSParser *p, const char *reason)
{
    if (!JS_HasException(p->ctx))
        JS_ThrowSyntaxError(p->ctx, "Simple TypeScript at byte %zu: %s",
                            (size_t)(p->tok.text - p->source), reason);
    return -1;
}

static int simple_mismatch(TSParser *p, const char *reason)
{
    JS_ThrowTypeError(p->ctx, "Simple TypeScript at byte %zu: %s",
                      (size_t)(p->tok.text - p->source), reason);
    return -1;
}

static int simple_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int simple_letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '$' || c == '_';
}

/* ECMAScript line and paragraph separators (UTF-8). */
static int simple_separator(const char *s, const char *end)
{
    return end - s >= 3 && (unsigned char)s[0] == 0xe2 &&
           (unsigned char)s[1] == 0x80 &&
           ((unsigned char)s[2] == 0xa8 || (unsigned char)s[2] == 0xa9);
}

static void simple_next(TSParser *p)
{
    const char *s = p->cursor, *end = p->end;
    p->newline = 0;
    while (s < end) {
        if (simple_separator(s, end)) {
            p->newline = 1;
            s += 3;
        } else if (strchr(" \t\v\f\n\r", *s)) {
            p->newline |= *s == '\n' || *s == '\r';
            s++;
        } else if (end - s >= 2 && s[0] == '/' && s[1] == '/') {
            while (s < end && *s != '\n' && *s != '\r' && !simple_separator(s, end)) s++;
        } else if (end - s >= 2 && s[0] == '/' && s[1] == '*') {
            s += 2;
            while (end - s >= 2 && !(s[0] == '*' && s[1] == '/')) {
                p->newline |= *s == '\n' || *s == '\r' || simple_separator(s, end);
                s++;
            }
            if (end - s < 2) {
                p->tok.text = s;
                simple_error(p, "unterminated comment");
                s = end;
                break;
            }
            s += 2;
        } else {
            break;
        }
    }
    p->tok = (TSToken){s, 0, TS_END};
    if (s == end) {
        p->cursor = end;
        return;
    }
    char first = *s++;
    if (simple_letter(first)) {
        p->tok.kind = TS_WORD;
        while (s < end && (simple_digit(*s) || simple_letter(*s))) s++;
    } else if (first == '\'' || first == '"') {
        p->tok.kind = TS_STRING;
        while (s < end && *s != first && *s != '\r' && *s != '\n') {
            if (*s == '\\' && s + 1 < end) s++;
            s++;
        }
        if (s == end || *s != first)
            simple_error(p, "unterminated string");
        else
            s++;
    } else if (simple_digit(first) || (first == '.' && s < end && simple_digit(*s))) {
        p->tok.kind = TS_NUMBER;
        while (s < end && simple_digit(*s)) s++;
        if (s < end && *s == 'n') {
            p->tok.kind = TS_BIGINT;
            s++;
        } else {
            if (first != '.' && s < end && *s == '.') {
                s++;
                while (s < end && simple_digit(*s)) s++;
            }
            if (s < end && (*s == 'e' || *s == 'E')) {
                s++;
                if (s < end && (*s == '+' || *s == '-')) s++;
                while (s < end && simple_digit(*s)) s++;
            }
        }
    } else {
        p->tok.kind = TS_PUNCT;
        if (s < end && *s == '=' && strchr("=!<>", first)) {
            s++;
            if (s < end && *s == '=' && (first == '=' || first == '!')) s++;
        } else if (s < end && *s == first && strchr("+-*&|", first)) {
            s++; /* do not reinterpret x++ or x-- as two arithmetic signs */
        }
    }
    p->tok.size = (size_t)(s - p->tok.text);
    p->cursor = s;
}

static int simple_is(TSParser *p, const char *s)
{
    return p->tok.size == strlen(s) && !memcmp(p->tok.text, s, p->tok.size);
}

static int simple_take(TSParser *p, const char *s)
{
    if (!simple_is(p, s)) return 0;
    simple_next(p);
    return 1;
}

static int simple_end(TSParser *p)
{
    if (!simple_take(p, ";") && p->tok.kind != TS_END && !simple_is(p, "}") &&
        (!p->newline || simple_is(p, "(")))
        return simple_error(p, "expected end of statement");
    return 0;
}

static TSBinding *simple_find(TSParser *p)
{
    for (int i = p->count - 1; i >= 0; --i) {
        TSToken id = p->bindings[i].name;
        if (id.size == p->tok.size && !memcmp(id.text, p->tok.text, id.size))
            return &p->bindings[i];
    }
    return NULL;
}

static TSBinding *simple_declare(TSParser *p, int kind)
{
    TSBinding *old = simple_find(p);
    if (p->tok.kind != TS_WORD || p->count == TS_BINDINGS ||
        (old && old >= p->bindings + p->scope)) {
        simple_error(p, "invalid, duplicate or excessive declarations");
        return NULL;
    }
    TSBinding *b = &p->bindings[p->count++];
    *b = (TSBinding){p->tok, kind, JS_WHALE_UNKNOWN, -1};
    simple_next(p);
    return b;
}

/* Preserve line breaks for ASI and source locations. */
static void simple_erase(TSParser *p, const char *start, const char *end)
{
    for (; start < end; start++) {
        if (simple_separator(start, end)) start += 2;
        else if (*start != '\n' && *start != '\r') p->body[start - p->source] = ' ';
    }
}

static int simple_type(TSParser *p, const char *start)
{
    TSBinding *alias = simple_find(p);
    int type;
    if (simple_is(p, "number")) type = JS_WHALE_NUMBER;
    else if (simple_is(p, "string")) type = JS_WHALE_STRING;
    else if (simple_is(p, "boolean")) type = JS_WHALE_BOOLEAN;
    else if (simple_is(p, "bigint")) type = JS_WHALE_BIGINT;
    else if (alias && alias->kind == TS_ALIAS && alias->type) type = alias->type;
    else return simple_error(p, "expected a primitive type or simple alias");
    simple_erase(p, start, p->cursor);
    simple_next(p);
    return type;
}

static int simple_annotation(TSParser *p)
{
    const char *start = p->tok.text;
    return simple_take(p, ":") ? simple_type(p, start) : JS_WHALE_UNKNOWN;
}

static int simple_expr(TSParser *p, int min_prec, int depth);

/* A NULL signature is reserved for the variadic console.log statement. */
static int simple_call(TSParser *p, const JSWhaleTypeHint *sig, int depth)
{
    if (!simple_take(p, "(")) return simple_error(p, "expected '('");
    size_t n = 0;
    if (!simple_is(p, ")")) {
        do {
            int arg = simple_expr(p, 0, depth + 1);
            if (arg < 0) return -1;
            if (sig && (n >= (size_t)sig->argc || (int)sig->args[n] != arg))
                return simple_mismatch(p, "argument type or count mismatch");
            n++;
        } while (simple_take(p, ","));
    }
    if (!simple_take(p, ")")) return simple_error(p, "expected ')'");
    if (sig && n != (size_t)sig->argc)
        return simple_mismatch(p, "argument count mismatch");
    return 0;
}

static int simple_primary(TSParser *p, int depth)
{
    if (simple_take(p, "(")) {
        int type = simple_expr(p, 0, depth + 1);
        if (type < 0 || !simple_take(p, ")")) return simple_error(p, "expected ')'");
        return type;
    }
    if (simple_is(p, "!") || simple_is(p, "-") || simple_is(p, "+")) {
        char op = *p->tok.text;
        simple_next(p);
        int type = simple_expr(p, 5, depth + 1);
        if (type < 0) return -1;
        if (op == '!') return JS_WHALE_BOOLEAN;
        if (type == JS_WHALE_NUMBER || (op == '-' && type == JS_WHALE_BIGINT))
            return type;
        return simple_mismatch(p, "invalid numeric operand");
    }
    int type;
    if (p->tok.kind == TS_STRING) type = JS_WHALE_STRING;
    else if (p->tok.kind == TS_NUMBER) type = JS_WHALE_NUMBER;
    else if (p->tok.kind == TS_BIGINT) type = JS_WHALE_BIGINT;
    else if (simple_is(p, "true") || simple_is(p, "false")) type = JS_WHALE_BOOLEAN;
    else {
        TSBinding *b = simple_find(p);
        if (!b || b->kind == TS_ALIAS || !b->type)
            return simple_error(p, "unsupported expression or unresolved binding");
        simple_next(p);
        if (b->kind == TS_FUNCTION &&
            simple_call(p, &p->out->hints[b->signature], depth) < 0)
            return -1;
        return b->type;
    }
    simple_next(p);
    return type;
}

static int simple_precedence(TSParser *p)
{
    if (simple_is(p, "===") || simple_is(p, "!==")) return 1;
    if (simple_is(p, "<") || simple_is(p, ">") ||
        simple_is(p, "<=") || simple_is(p, ">=")) return 2;
    if (simple_is(p, "+") || simple_is(p, "-")) return 3;
    if (simple_is(p, "*") || simple_is(p, "/") || simple_is(p, "%")) return 4;
    return 0;
}

static int simple_expr(TSParser *p, int min_prec, int depth)
{
    if (depth >= TS_DEPTH) return simple_error(p, "expression too deep");
    int lhs = simple_primary(p, depth);
    if (lhs < 0) return -1;
    int prec;
    while ((prec = simple_precedence(p)) > min_prec) {
        int add = simple_is(p, "+");
        simple_next(p);
        int rhs = simple_expr(p, prec, depth + 1);
        if (rhs < 0) return -1;
        if (add && (lhs == JS_WHALE_STRING || rhs == JS_WHALE_STRING))
            lhs = JS_WHALE_STRING;
        else if (lhs != rhs || (prec > 2 && lhs != JS_WHALE_NUMBER && lhs != JS_WHALE_BIGINT))
            return simple_mismatch(p, "incompatible binary operands");
        else if (prec <= 2)
            lhs = JS_WHALE_BOOLEAN;
    }
    if (!min_prec && simple_take(p, "?")) {
        int yes = simple_expr(p, 0, depth + 1);
        if (yes < 0 || !simple_take(p, ":")) return simple_error(p, "expected ':'");
        int no = simple_expr(p, 0, depth + 1);
        if (no < 0) return -1;
        if (yes != no) return simple_error(p, "mixed conditional result needs full TypeScript");
        return yes;
    }
    return lhs;
}

static int simple_variable(TSParser *p)
{
    int kind = simple_is(p, "const") ? TS_CONST_VALUE : TS_VALUE;
    simple_next(p);
    TSBinding *b = simple_declare(p, kind);
    if (!b) return -1;
    int type = simple_annotation(p);
    if (type < 0 || !simple_take(p, "=")) return simple_error(p, "expected initializer");
    int value = simple_expr(p, 0, 0);
    if (value < 0) return -1;
    if (type && type != value) return simple_mismatch(p, "initializer type mismatch");
    b->type = value;
    return simple_end(p);
}

/* Return 0 for an expression beginning with a variable, 1 for an assignment. */
static int simple_assignment(TSParser *p)
{
    TSBinding *b = simple_find(p);
    if (!b || (b->kind != TS_VALUE && b->kind != TS_CONST_VALUE)) return 0;
    TSToken id = p->tok;
    int newline = p->newline;
    simple_next(p);
    if (!simple_take(p, "=")) {
        p->tok = id;
        p->cursor = id.text + id.size;
        p->newline = newline;
        return 0;
    }
    if (b->kind == TS_CONST_VALUE) return simple_mismatch(p, "cannot assign to a constant");
    int value = simple_expr(p, 0, 0);
    if (value < 0) return -1;
    if (b->type != value) return simple_mismatch(p, "assignment type mismatch");
    return simple_end(p) < 0 ? -1 : 1;
}

static int simple_is_variable(TSParser *p)
{
    return simple_is(p, "const") || simple_is(p, "let") || simple_is(p, "var");
}

static int simple_function(TSParser *p)
{
    JSWhaleType args[TS_PARAMS];
    int argc = 0;
    TSBinding *fn = simple_declare(p, TS_FUNCTION);
    if (!fn || !simple_take(p, "(")) return simple_error(p, "expected named function");
    p->scope = p->count;
    if (!simple_is(p, ")")) {
        do {
            TSBinding *param = simple_declare(p, TS_VALUE);
            if (!param || argc == TS_PARAMS) return simple_error(p, "invalid parameter list");
            param->type = simple_annotation(p);
            if (param->type <= 0) return simple_error(p, "parameter requires a type");
            args[argc++] = (JSWhaleType)param->type;
        } while (simple_take(p, ","));
    }
    if (!simple_take(p, ")")) return simple_error(p, "expected ')'");
    fn->type = simple_annotation(p);
    if (fn->type < 0 || !simple_take(p, "{")) return simple_error(p, "expected function body");

    JSWhaleTSResult *out = p->out;
    JSWhaleTypeHint *hints = js_realloc(p->ctx, out->hints, (out->count + 1) * sizeof(*hints));
    if (!hints) return -1;
    out->hints = hints;
    fn->signature = (int)out->count;
    JSWhaleTypeHint *h = &hints[out->count++];
    *h = (JSWhaleTypeHint){.argc = argc};
    JSValue name = JS_NewStringLen(p->ctx, fn->name.text, fn->name.size);
    if (JS_IsException(name)) return -1;
    h->name = JS_ToCString(p->ctx, name);
    JS_FreeValue(p->ctx, name);
    if (!h->name) return -1;
    if (argc) {
        JSWhaleType *copy = js_malloc(p->ctx, sizeof(*copy) * argc);
        if (!copy) return -1;
        h->args = memcpy(copy, args, sizeof(*copy) * argc);
    }

    while (!simple_is(p, "return")) {
        if (simple_is_variable(p)) {
            if (simple_variable(p) < 0) return -1;
        } else {
            int assigned = simple_assignment(p);
            if (assigned < 0) return -1;
            if (!assigned) break;
        }
    }
    if (!simple_take(p, "return") || p->newline)
        return simple_error(p, "expected return expression on the same line");
    int result = simple_expr(p, 0, 0);
    if (result < 0) return -1;
    if (fn->type && fn->type != result) return simple_mismatch(p, "return type mismatch");
    fn->type = result;
    if (simple_end(p) < 0 || !simple_take(p, "}")) return simple_error(p, "expected '}'");
    p->count = p->scope;
    p->scope = 0;
    return 0;
}

/* Erased alias names cannot be checked by the JS parser. */
static int simple_reserved_alias(TSParser *p)
{
    static const char *const reserved[] = {
        "number", "string", "boolean", "bigint", "any", "unknown", "never",
        "symbol", "object", "undefined", "null", "void", "true", "false",
        "break", "case", "catch", "class", "const", "continue", "debugger",
        "default", "delete", "do", "else", "enum", "export", "extends",
        "finally", "for", "function", "if", "import", "in", "instanceof",
        "new", "return", "super", "switch", "this", "throw", "try", "typeof",
        "var", "while", "with", "let", "yield", "implements", "interface",
        "package", "private", "protected", "public", "static"
    };
    for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++)
        if (simple_is(p, reserved[i])) return 1;
    return 0;
}

static int simple_script(TSParser *p)
{
    simple_next(p);
    while (p->tok.kind != TS_END && !JS_HasException(p->ctx)) {
        const char *start = p->tok.text;
        if (simple_take(p, ";")) continue;
        if (simple_take(p, "type")) {
            if (p->newline || simple_reserved_alias(p)) return simple_error(p, "invalid alias name");
            TSBinding *alias = simple_declare(p, TS_ALIAS);
            if (!alias || !simple_take(p, "=")) return simple_error(p, "expected alias");
            alias->type = simple_type(p, start);
            if (alias->type < 0 || simple_end(p) < 0) return -1;
            /* Keep adjacent expressions separate even without explicit semicolons. */
            p->body[start - p->source] = ';';
        } else if (simple_take(p, "function")) {
            if (simple_function(p) < 0) return -1;
        } else if (simple_is_variable(p)) {
            if (simple_variable(p) < 0) return -1;
        } else {
            int assigned = simple_assignment(p);
            if (assigned < 0) return -1;
            if (assigned) continue;
            if (!simple_find(p) && simple_take(p, "console")) {
                if (!simple_take(p, ".") || !simple_take(p, "log"))
                    return simple_error(p, "expected console.log");
                if (simple_call(p, NULL, 0) < 0) return -1;
            } else if (simple_expr(p, 0, 0) < 0) {
                return -1;
            }
            if (simple_end(p) < 0) return -1;
        }
    }
    return JS_HasException(p->ctx) ? -1 : 0;
}

int JS_WhaleTSCompileSimple(JSContext *ctx, const char *source, size_t len,
                            JSWhaleTSResult *out)
{
    static const char strict[] = "\"use strict\";\n";
    *out = (JSWhaleTSResult){0};
    if (!source || len > SIZE_MAX - sizeof(strict) || memchr(source, 0, len)) {
        JS_ThrowTypeError(ctx, "Invalid simple TypeScript source");
        return -1;
    }
    TSParser *p = js_mallocz(ctx, sizeof(*p));
    if (!p) return -1;
    char *js = js_malloc(ctx, len + sizeof(strict));
    int rc = -1;
    if (!js) goto done;
    p->ctx = ctx;
    p->out = out;
    p->cursor = p->source = source;
    p->end = source + len;
    p->body = js + sizeof(strict) - 1;
    memcpy(js, strict, sizeof(strict) - 1);
    memcpy(p->body, source, len);
    p->body[len] = 0;
    if (len >= 3 && !memcmp(source, "\xef\xbb\xbf", 3)) p->cursor += 3;
    if (simple_script(p) < 0) goto done;

    /* QuickJS owns final validation of JS lexical rules and reserved names. */
    JSValue code = JS_Eval(ctx, js, len + sizeof(strict) - 1, "<simple.ts>",
                           JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(code)) goto done;
    JS_FreeValue(ctx, code);
    JSValue text = JS_NewStringLen(ctx, js, len + sizeof(strict) - 1);
    if (JS_IsException(text)) goto done;
    out->js = JS_ToCStringLen(ctx, &out->len, text);
    JS_FreeValue(ctx, text);
    if (out->js) rc = 0;
done:
    js_free(ctx, js);
    js_free(ctx, p);
    if (rc) JS_WhaleTSFree(ctx, out);
    return rc;
}

int JS_WhaleTSCompileSimpleFile(JSContext *ctx, const char *path, JSWhaleTSResult *out)
{
    *out = (JSWhaleTSResult){0};
    FILE *stream = NULL;
#ifdef _WIN32
    int n = path ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0) : 0;
    if (n > 0 && n <= 32767) {
        wchar_t *wide = js_malloc(ctx, n * sizeof(*wide));
        if (!wide) return -1;
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, n))
            stream = _wfopen(wide, L"rb");
        js_free(ctx, wide);
    }
#else
    if (path) stream = fopen(path, "rb");
#endif
    if (!stream) {
        JS_ThrowInternalError(ctx, "Cannot read %s", path ? path : "(null)");
        return -1;
    }
    size_t len;
    char *source = ts_read_stream(ctx, stream, path, &len);
    if (!source) return -1;
    int rc = JS_WhaleTSCompileSimple(ctx, source, len, out);
    js_free(ctx, source);
    return rc;
}
