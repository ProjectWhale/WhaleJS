/* In-process checker for small, strictly typed scripts. Parse the supported
   grammar rather than guessing whether a colon is a type annotation. The
   input stays immutable so bindings can point directly at their names. */
enum { TS_BINDINGS = 256, TS_PARAMS = 32, TS_DEPTH = 64, TS_MEMBERS = 1024 };
enum { TS_END, TS_WORD, TS_STRING, TS_NUMBER, TS_BIGINT, TS_PUNCT };
enum { TS_VALUE, TS_CONST_VALUE, TS_FUNCTION, TS_ALIAS, TS_CLASS };
/* Primitive types share the public enum. Keep object structure until the
   hint boundary. Fresh literals additionally get excess property checks. */
enum { TS_VOID = JS_WHALE_BIGINT + 1, TS_RECORD, TS_FRESH = 0x10000 };
enum { TS_UNSET, TS_FIELD_INIT, TS_CTOR_INIT };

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
    int argc, args[TS_PARAMS];
} TSSignature;

typedef struct {
    TSBinding field;
    int next, initialized;
} TSMember;

typedef struct {
    int first, constructor;
} TSObject;

typedef struct {
    JSContext *ctx;
    JSWhaleTSResult *out;
    const char *source, *cursor, *end;
    char *body;
    TSToken tok;
    int newline, count, scope;
    TSBinding bindings[TS_BINDINGS];
    const char *owner;
    int receiver, phase, type_depth;
    int object_count, member_count, signature_count;
    TSObject objects[TS_BINDINGS];
    TSMember members[TS_MEMBERS];
    TSSignature signatures[TS_BINDINGS];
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

/* Objects hold links into a common member pool so that a nested literal
   can allocate its own fields while the outer object is being parsed. */
static int simple_new_object(TSParser *p)
{
    if (p->object_count == TS_BINDINGS)
        return simple_error(p, "too many object types");
    p->objects[p->object_count] = (TSObject){-1, -1};
    return TS_RECORD + p->object_count++;
}

static TSObject *simple_object(TSParser *p, int type)
{
    return &p->objects[(type & ~TS_FRESH) - TS_RECORD];
}

static JSWhaleType simple_category(int type)
{
    return type >= TS_RECORD ? JS_WHALE_OBJECT : (JSWhaleType)type;
}

static TSMember *simple_member(TSParser *p, int type, TSToken key)
{
    if (type < TS_RECORD) return NULL;
    for (int n = simple_object(p, type)->first; n >= 0; n = p->members[n].next) {
        TSToken name = p->members[n].field.name;
        if (key.size == name.size && !memcmp(key.text, name.text, key.size))
            return &p->members[n];
    }
    return NULL;
}

static TSMember *simple_add_member(TSParser *p, int type)
{
    /* The special __proto__ initializer changes the prototype instead of
       defining an own property. Keep it out of the structural subset. */
    if (p->tok.kind != TS_WORD || simple_is(p, "__proto__") ||
        simple_member(p, type, p->tok) || p->member_count == TS_MEMBERS) {
        simple_error(p, "invalid, duplicate or excessive object members");
        return NULL;
    }
    TSObject *obj = simple_object(p, type);
    TSMember *m = &p->members[p->member_count];
    m->field = (TSBinding){p->tok, TS_VALUE, JS_WHALE_UNKNOWN, -1};
    m->next = obj->first;
    obj->first = p->member_count++;
    simple_next(p);
    return m;
}

/* Instance field initializers run before any constructor assignment, even
   if their declarations follow the constructor in the source text. */
static int simple_readable(TSParser *p, TSMember *m)
{
    return m->field.type && (!p->phase || (m->initialized && m->initialized <= p->phase));
}

/* Match by named members, including method argument and result types.
   Bound work even for deeply shared subgraphs of previously declared types. */
static int simple_compatible(TSParser *p, int expected, int actual, int depth, int *budget)
{
    if (expected == actual) return 1;
    if (expected < TS_RECORD || actual < TS_RECORD || depth >= TS_DEPTH) return 0;
    if (actual & TS_FRESH) {
        for (int n = simple_object(p, actual)->first; n >= 0; n = p->members[n].next)
            if (!simple_member(p, expected, p->members[n].field.name))
                return 0;
    }
    for (int n = simple_object(p, expected)->first; n >= 0; n = p->members[n].next) {
        TSBinding *need = &p->members[n].field;
        TSMember *m = simple_member(p, actual, need->name);
        if (!m || --*budget < 0 || m->field.kind != need->kind)
            return 0;
        int field_type = m->field.type;
        if (!(actual & TS_FRESH)) field_type &= ~TS_FRESH;
        if (!simple_compatible(p, need->type, field_type, depth + 1, budget))
            return 0;
        if (need->kind == TS_FUNCTION) {
            TSSignature *a = &p->signatures[need->signature];
            TSSignature *b = &p->signatures[m->field.signature];
            if (a->argc != b->argc) return 0;
            for (int i = 0; i < a->argc; i++)
                if (!simple_compatible(p, b->args[i], a->args[i], depth + 1, budget))
                    return 0;
        }
    }
    return 1;
}

static int simple_matches(TSParser *p, int expected, int actual)
{
    int budget = TS_MEMBERS * 2;
    return simple_compatible(p, expected, actual, 0, &budget);
}

static int simple_object_type(TSParser *p);
static int simple_expr(TSParser *p, int min_prec, int depth);

static int simple_type(TSParser *p, const char *start)
{
    TSBinding *alias = simple_find(p);
    int type;
    if (simple_is(p, "{")) {
        if (++p->type_depth > TS_DEPTH) return simple_error(p, "object type too deep");
        type = simple_object_type(p);
        p->type_depth--;
        if (type < 0) return -1;
    } else if (simple_is(p, "number")) type = JS_WHALE_NUMBER;
    else if (simple_is(p, "string")) type = JS_WHALE_STRING;
    else if (simple_is(p, "boolean")) type = JS_WHALE_BOOLEAN;
    else if (simple_is(p, "bigint")) type = JS_WHALE_BIGINT;
    else if (alias && (alias->kind == TS_ALIAS || alias->kind == TS_CLASS) && alias->type)
        type = alias->type;
    else return simple_error(p, "unsupported or unknown type");
    simple_erase(p, start, p->cursor);
    simple_next(p);
    return type;
}

static int simple_annotation(TSParser *p)
{
    const char *start = p->tok.text;
    return simple_take(p, ":") ? simple_type(p, start) : JS_WHALE_UNKNOWN;
}

static int simple_parameters(TSParser *p, int declare)
{
    if (p->signature_count == TS_BINDINGS || !simple_take(p, "("))
        return simple_error(p, "expected parameter list or too many signatures");
    int id = p->signature_count++;
    TSSignature *sig = &p->signatures[id];
    while (!simple_is(p, ")")) {
        if (sig->argc == TS_PARAMS || p->tok.kind != TS_WORD)
            return simple_error(p, "invalid parameter list");
        TSBinding *param = NULL;
        if (declare) {
            param = simple_declare(p, TS_VALUE);
            if (!param) return -1;
        } else {
            simple_next(p);
        }
        int type = simple_annotation(p);
        if (type <= 0) return simple_error(p, "parameter requires a type");
        if (param) param->type = type;
        sig->args[sig->argc++] = type;
        if (!simple_take(p, ",")) break;
    }
    if (!simple_take(p, ")")) return simple_error(p, "expected ')'");
    return id;
}

static int simple_result_type(TSParser *p)
{
    const char *start = p->tok.text;
    if (!simple_take(p, ":")) return JS_WHALE_UNKNOWN;
    if (!simple_is(p, "void")) return simple_type(p, start);
    simple_erase(p, start, p->cursor);
    simple_next(p);
    return TS_VOID;
}

/* Leave the closing brace current so simple_type can erase exactly through
   that token, including nested declarations but no following JS syntax. */
static int simple_object_type(TSParser *p)
{
    int type = simple_new_object(p);
    if (type < 0) return -1;
    simple_next(p);
    while (!simple_is(p, "}")) {
        TSMember *m = simple_add_member(p, type);
        if (!m) return -1;
        if (simple_is(p, "(")) {
            m->field.kind = TS_FUNCTION;
            m->field.signature = simple_parameters(p, 0);
            if (m->field.signature < 0) return -1;
            m->field.type = simple_result_type(p);
        } else {
            m->field.type = simple_annotation(p);
        }
        if (m->field.type <= 0) return simple_error(p, "member requires a type");
        m->initialized = TS_FIELD_INIT;
        if (!simple_take(p, ",") && simple_end(p) < 0) return -1;
    }
    return type;
}

static int simple_literal(TSParser *p, int depth)
{
    int type = simple_new_object(p);
    if (type < 0) return -1;
    while (!simple_is(p, "}")) {
        TSBinding *shorthand = simple_find(p);
        TSMember *m = simple_add_member(p, type);
        if (!m) return -1;
        if (simple_take(p, ":")) {
            m->field.type = simple_expr(p, 0, depth + 1);
            if (m->field.type < 0) return -1;
        } else if (shorthand && shorthand->type &&
                   (shorthand->kind == TS_VALUE || shorthand->kind == TS_CONST_VALUE)) {
            m->field.type = shorthand->type;
        } else {
            return simple_error(p, "expected property initializer");
        }
        if (m->field.type == TS_VOID) return simple_mismatch(p, "expected a field value");
        m->initialized = TS_FIELD_INIT;
        if (!simple_take(p, ",")) break;
    }
    if (!simple_take(p, "}")) return simple_error(p, "expected '}'");
    return type | TS_FRESH;
}

/* A NULL signature is reserved for the variadic console.log statement. */
static int simple_call(TSParser *p, const TSSignature *sig, int depth)
{
    if (!simple_take(p, "(")) return simple_error(p, "expected '('");
    size_t n = 0;
    if (!simple_is(p, ")")) {
        do {
            int arg = simple_expr(p, 0, depth + 1);
            if (arg < 0) return -1;
            if (sig && (n >= (size_t)sig->argc || !simple_matches(p, sig->args[n], arg)))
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
    if (simple_take(p, "{")) return simple_literal(p, depth);
    if (simple_take(p, "this")) {
        if (!p->receiver) return simple_error(p, "this outside a class");
        return p->receiver;
    }
    if (simple_take(p, "new")) {
        TSBinding *cls = simple_find(p);
        if (!cls || cls->kind != TS_CLASS || cls->type == p->receiver)
            return simple_error(p, "expected a previously defined class");
        int id = simple_object(p, cls->type)->constructor;
        const TSSignature empty = {0};
        simple_next(p);
        if (simple_call(p, id < 0 ? &empty : &p->signatures[id], depth) < 0)
            return -1;
        return cls->type;
    }
    if (p->tok.kind == TS_STRING) type = JS_WHALE_STRING;
    else if (p->tok.kind == TS_NUMBER) type = JS_WHALE_NUMBER;
    else if (p->tok.kind == TS_BIGINT) type = JS_WHALE_BIGINT;
    else if (simple_is(p, "true") || simple_is(p, "false")) type = JS_WHALE_BOOLEAN;
    else {
        TSBinding *b = simple_find(p);
        if (!b || b->kind == TS_ALIAS || b->kind == TS_CLASS || !b->type)
            return simple_error(p, "unsupported expression or unresolved binding");
        simple_next(p);
        if (b->kind == TS_FUNCTION &&
            simple_call(p, &p->signatures[b->signature], depth) < 0)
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
    while (simple_take(p, ".")) {
        TSMember *m = simple_member(p, lhs, p->tok);
        if (!m) return simple_mismatch(p, "unknown member");
        if (!simple_readable(p, m))
            return simple_mismatch(p, "member read before initialization");
        simple_next(p);
        if (m->field.kind == TS_FUNCTION &&
            simple_call(p, &p->signatures[m->field.signature], depth) < 0)
            return -1;
        lhs = m->field.type & ~TS_FRESH;
    }
    int prec;
    while ((prec = simple_precedence(p)) > min_prec) {
        int add = simple_is(p, "+");
        simple_next(p);
        int rhs = simple_expr(p, prec, depth + 1);
        if (rhs < 0) return -1;
        if (lhs == TS_VOID || rhs == TS_VOID)
            return simple_mismatch(p, "void expression has no value");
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
    if (value == TS_VOID || (type && !simple_matches(p, type, value)))
        return simple_mismatch(p, "initializer type mismatch");
    b->type = type ? type : value & ~TS_FRESH;
    if (simple_end(p) < 0) return -1;
    return ts_add_local(p->ctx, p->out, p->owner, b->name.text, b->name.size,
                        simple_category(b->type));
}

/* Look ahead through a dotted path. Expressions such as obj.method()
   start the same way, so restore the token unless an '=' follows. */
static int simple_assignment(TSParser *p)
{
    TSBinding *b = simple_find(p);
    int self = p->receiver && simple_is(p, "this");
    if (!self && (!b || (b->kind != TS_VALUE && b->kind != TS_CONST_VALUE))) return 0;
    TSToken id = p->tok;
    int newline = p->newline;
    int type = self ? p->receiver : b->type;
    TSMember *field = NULL;
    simple_next(p);
    while (simple_take(p, ".")) {
        if (field && !simple_readable(p, field))
            return simple_mismatch(p, "member read before initialization");
        field = simple_member(p, type, p->tok);
        if (!field) return simple_mismatch(p, "unknown member");
        type = field->field.type;
        simple_next(p);
        if (field->field.kind == TS_FUNCTION) break;
    }
    if (!simple_take(p, "=")) {
        p->tok = id;
        p->cursor = id.text + id.size;
        p->newline = newline;
        return 0;
    }
    if ((!field && (self || b->kind == TS_CONST_VALUE)) ||
        (field && field->field.kind == TS_FUNCTION))
        return simple_mismatch(p, "cannot assign to this target");
    int value = simple_expr(p, 0, 0);
    if (value < 0) return -1;
    if (!simple_matches(p, type, value)) return simple_mismatch(p, "assignment type mismatch");
    if (field && self && p->phase == TS_CTOR_INIT && !field->initialized)
        field->initialized = TS_CTOR_INIT;
    return simple_end(p) < 0 ? -1 : 1;
}

static int simple_is_variable(TSParser *p)
{
    return simple_is(p, "const") || simple_is(p, "let") || simple_is(p, "var");
}

static int simple_hint(TSParser *p, TSBinding *fn)
{
    JSWhaleTSResult *out = p->out;
    TSSignature *sig = &p->signatures[fn->signature];
    JSWhaleTypeHint *hints = js_realloc(p->ctx, out->hints, (out->count + 1) * sizeof(*hints));
    if (!hints) return -1;
    out->hints = hints;
    JSWhaleTypeHint *h = &hints[out->count++];
    *h = (JSWhaleTypeHint){.argc = sig->argc};
    JSValue name = JS_NewStringLen(p->ctx, fn->name.text, fn->name.size);
    if (JS_IsException(name)) return -1;
    h->name = JS_ToCString(p->ctx, name);
    JS_FreeValue(p->ctx, name);
    if (!h->name) return -1;
    if (sig->argc) {
        JSWhaleType *args = js_malloc(p->ctx, sizeof(*args) * sig->argc);
        if (!args) return -1;
        for (int i = 0; i < sig->argc; i++)
            args[i] = simple_category(sig->args[i]);
        h->args = args;
    }
    p->owner = h->name;
    return 0;
}

static int simple_function(TSParser *p, TSBinding *fn, int constructor)
{
    if (!fn) return -1;
    p->scope = p->count;
    fn->signature = simple_parameters(p, 1);
    if (fn->signature < 0) return -1;
    fn->type = constructor ? TS_VOID : simple_result_type(p);
    if (fn->type < 0 || !simple_take(p, "{")) return simple_error(p, "expected function body");
    if (simple_hint(p, fn) < 0) return -1;
    p->phase = constructor ? TS_CTOR_INIT : TS_UNSET;

    while (!simple_is(p, "return") && !simple_is(p, "}")) {
        if (simple_take(p, ";")) continue;
        if (simple_is_variable(p)) {
            if (simple_variable(p) < 0) return -1;
        } else {
            int assigned = simple_assignment(p);
            if (assigned < 0) return -1;
            if (!assigned && (simple_expr(p, 0, 0) < 0 || simple_end(p) < 0))
                return -1;
        }
    }
    int result = TS_VOID;
    if (!constructor && simple_take(p, "return")) {
        if (p->newline) return simple_error(p, "expected return expression on the same line");
        result = simple_expr(p, 0, 0);
        if (result < 0 || simple_end(p) < 0) return -1;
    }
    if (fn->type && !simple_matches(p, fn->type, result))
        return simple_mismatch(p, "return type mismatch");
    if (!fn->type) fn->type = result & ~TS_FRESH;
    if (!simple_take(p, "}")) return simple_error(p, "expected '}'");
    p->count = p->scope;
    p->scope = p->phase = 0;
    p->owner = NULL;
    return 0;
}

static int simple_class(TSParser *p)
{
    TSBinding *cls = simple_declare(p, TS_CLASS);
    if (!cls || (cls->type = simple_new_object(p)) < 0) return -1;
    int interfaces[TS_BINDINGS], count = 0;
    const char *start = p->tok.text;
    if (simple_take(p, "implements")) {
        do {
            TSBinding *alias = simple_find(p);
            if (!alias || alias->kind != TS_ALIAS || alias->type < TS_RECORD ||
                count == TS_BINDINGS)
                return simple_error(p, "expected a named interface");
            interfaces[count++] = alias->type;
            simple_next(p);
        } while (simple_take(p, ","));
        simple_erase(p, start, p->tok.text);
    }
    if (!simple_take(p, "{")) return simple_error(p, "expected class body");
    TSObject *obj = simple_object(p, cls->type);
    p->receiver = cls->type;
    while (!simple_take(p, "}")) {
        if (simple_take(p, ";")) continue;
        if (simple_take(p, "constructor")) {
            TSBinding ctor = { .name = cls->name, .kind = TS_FUNCTION };
            if (obj->constructor >= 0) return simple_error(p, "duplicate constructor");
            if (simple_function(p, &ctor, 1) < 0) return -1;
            obj->constructor = ctor.signature;
            continue;
        }
        TSMember *m = simple_add_member(p, cls->type);
        if (!m) return -1;
        if (simple_is(p, "(")) {
            m->field.kind = TS_FUNCTION;
            if (simple_function(p, &m->field, 0) < 0) return -1;
            m->initialized = TS_FIELD_INIT;
        } else {
            int declared = simple_annotation(p);
            if (declared < 0) return -1;
            if (simple_take(p, "=")) {
                p->phase = TS_FIELD_INIT;
                int init = simple_expr(p, 0, 0);
                p->phase = TS_UNSET;
                if (init < 0) return -1;
                if (init == TS_VOID || (declared && !simple_matches(p, declared, init)))
                    return simple_mismatch(p, "field type mismatch");
                if (!declared) declared = init & ~TS_FRESH;
                m->initialized = TS_FIELD_INIT;
            }
            if (!declared) return simple_error(p, "field requires a type or initializer");
            m->field.type = declared;
            if (simple_end(p) < 0) return -1;
        }
    }
    p->receiver = 0;
    for (int n = obj->first; n >= 0; n = p->members[n].next)
        if (!p->members[n].initialized)
            return simple_mismatch(p, "class field not initialized");
    for (int i = 0; i < count; i++)
        if (!simple_matches(p, interfaces[i], cls->type))
            return simple_mismatch(p, "class does not implement interface");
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
        if (simple_take(p, "interface")) {
            if (p->newline || simple_reserved_alias(p)) return simple_error(p, "invalid interface name");
            TSBinding *alias = simple_declare(p, TS_ALIAS);
            if (!alias || !simple_is(p, "{")) return simple_error(p, "expected interface body");
            alias->type = simple_type(p, start);
            if (alias->type < 0) return -1;
            p->body[start - p->source] = ';';
        } else if (simple_take(p, "class")) {
            if (simple_class(p) < 0) return -1;
        } else if (simple_take(p, "type")) {
            if (p->newline || simple_reserved_alias(p)) return simple_error(p, "invalid alias name");
            TSBinding *alias = simple_declare(p, TS_ALIAS);
            if (!alias || !simple_take(p, "=")) return simple_error(p, "expected alias");
            alias->type = simple_type(p, start);
            if (alias->type < 0 || simple_end(p) < 0) return -1;
            /* Keep adjacent expressions separate even without explicit semicolons. */
            p->body[start - p->source] = ';';
        } else if (simple_take(p, "function")) {
            if (simple_function(p, simple_declare(p, TS_FUNCTION), 0) < 0) return -1;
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

static int simple_analyze(JSContext *ctx, const char *source, size_t len,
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

int JS_WhaleTSCompileSimple(JSContext *ctx, const char *source, size_t len,
                            JSWhaleTSResult *out)
{
    if (simple_analyze(ctx, source, len, out) < 0)
        return -1;
    /* The source-only API must still reject JS syntax errors. */
    JSValue code = JS_Eval(ctx, out->js, out->len, "<simple.ts>",
                           JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(code)) {
        JS_WhaleTSFree(ctx, out);
        return -1;
    }
    JS_FreeValue(ctx, code);
    return 0;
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
