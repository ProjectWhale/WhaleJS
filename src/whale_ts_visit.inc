/* QuickJS passes positions into the original source. The small expression
   checker can prove some types but must never decide where JS syntax ends.
   Keep concrete type errors, and leave unfamiliar JS expressions dynamic. */
static void simple_at(TSParser *p, const char *pos)
{
    p->cursor = pos;
    simple_next(p);
}

static int simple_infer(TSParser *p, int statement)
{
    int type = TS_ANY;
    p->probing = 1;
    if (!statement || !simple_assignment(p)) {
        int result = simple_expr(p, 0, 0);
        if (result > 0 && (p->tok.kind == TS_END || simple_is(p, ";") ||
                           simple_is(p, ",") || simple_is(p, "}") ||
                           (p->newline && !simple_is(p, "(") && !simple_is(p, "["))))
            type = result;
    }
    p->probing = 0;
    return JS_HasException(p->ctx) ? -1 : type;
}

static int simple_alias(TSParser *p)
{
    const char *start = p->tok.text;
    int is_interface = simple_is(p, "interface");
    simple_next(p);
    /* 'type' may be a variable, a function call or a label. */
    if (!is_interface && p->tok.kind != TS_WORD) return 0;
    if (p->newline || simple_reserved_alias(p))
        return simple_error(p, "invalid type declaration name");
    TSBinding *alias = simple_declare(p, TS_ALIAS);
    if (!alias) return -1;
    if (is_interface ? !simple_is(p, "{") : !simple_take(p, "="))
        return simple_error(p, "expected a type declaration");
    alias->type = simple_type(p, start);
    if (alias->type < 0 || (!is_interface && simple_end(p) < 0)) return -1;
    /* Preserve the boundary even if no semicolon was written. */
    p->body[start - p->source] = ';';
    return 0;
}

static int simple_begin_class(TSParser *p, const char *id, const char *pos)
{
    if (p->class_depth == TS_DEPTH) return simple_error(p, "classes nested too deeply");
    TSClass *c = &p->classes[p->class_depth++];
    *c = (TSClass){ .receiver = p->receiver };
    c->binding = id && p->tok.kind == TS_WORD ? simple_declare(p, TS_CLASS) : &c->unnamed;
    if (!c->binding || (c->binding->type = simple_new_object(p)) < 0) return -1;
    p->receiver = c->binding->type;
    simple_at(p, pos);
    if (simple_take(p, "implements")) {
        do {
            TSBinding *alias = simple_find(p);
            if (!alias || alias->kind != TS_ALIAS || alias->type < TS_RECORD ||
                c->count == TS_BINDINGS)
                return simple_error(p, "expected a named interface");
            c->interfaces[c->count++] = alias->type;
            simple_next(p);
        } while (simple_take(p, ","));
        simple_erase(p, pos, p->tok.text);
    }
    if (!c->count) simple_object(p, c->binding->type)->shape = TS_DYNAMIC;
    return 0;
}

static int simple_end_class(TSParser *p)
{
    TSClass *c = &p->classes[--p->class_depth];
    int type = c->binding->type;
    TSObject *obj = simple_object(p, type);
    for (int n = obj->first; n >= 0; n = p->members[n].next)
        if (!p->members[n].initialized)
            return simple_mismatch(p, "class field not initialized");
    for (int i = 0; i < c->count; i++)
        if (!simple_matches(p, c->interfaces[i], type))
            return simple_mismatch(p, "class does not implement interface");
    p->receiver = c->receiver;
    return 0;
}

static int simple_field(TSParser *p, int method, const char *id, const char *pos)
{
    TSClass *c = &p->classes[p->class_depth - 1];
    TSMember *m = NULL;
    if (id && p->tok.kind == TS_WORD) {
        if (method && simple_is(p, "constructor")) {
            c->method = c->binding;
            return 0;
        }
        m = simple_add_member(p, c->binding->type);
        if (!m) return -1;
        if (method) {
            m->field.kind = TS_FUNCTION;
            m->initialized = TS_FIELD_INIT;
            c->method = &m->field;
            return 0;
        }
    }
    simple_at(p, pos);
    int type = simple_annotation(p);
    if (type < 0 || !m) return type < 0 ? -1 : 0;
    int init = 0;
    if (simple_take(p, "=")) {
        int phase = p->phase;
        p->phase = TS_FIELD_INIT;
        init = simple_infer(p, 0);
        p->phase = phase;
        if (init < 0) return -1;
        if (init == TS_VOID || (type && !simple_matches(p, type, init)))
            return simple_mismatch(p, "field type mismatch");
    }
    m->field.type = type ? type : init ? init & ~TS_FRESH : TS_ANY;
    if (init || !type) m->initialized = TS_FIELD_INIT;
    return 0;
}

static int simple_begin_function(TSParser *p, int expression, const char *id)
{
    if (p->function_depth == TS_DEPTH || p->signature_count == TS_BINDINGS)
        return simple_error(p, "too many functions or too deeply nested");
    TSFunction *f = &p->functions[p->function_depth++];
    *f = (TSFunction){ .owner = p->owner, .count = p->count, .scope = p->scope,
                       .receiver = p->receiver, .phase = p->phase };
    TSClass *c = p->class_depth ? &p->classes[p->class_depth - 1] : NULL;
    if (c && c->method) {
        if (c->method == c->binding) {
            f->constructor = 1;
            f->binding = &f->unnamed;
            f->binding->name = c->binding->name;
            simple_object(p, c->binding->type)->constructor = p->signature_count;
        } else {
            f->binding = c->method;
        }
        c->method = NULL;
    } else {
        f->binding = id && p->tok.kind == TS_WORD ?
                     simple_declare(p, TS_FUNCTION) : &f->unnamed;
        if (!f->binding) return -1;
        if (!expression) f->count = p->count;
        p->receiver = 0;
    }
    f->binding->signature = p->signature_count++;
    f->binding->type = TS_ANY; /* recursion is valid before the first return */
    p->scope = p->count;
    p->owner = NULL;
    p->phase = f->constructor ? TS_CTOR_INIT : TS_UNSET;
    return 0;
}

static int simple_parameter(TSParser *p, TSFunction *f, const char *id, const char *pos)
{
    TSSignature *sig = &p->signatures[f->binding->signature];
    if (sig->argc == TS_PARAMS) return simple_error(p, "too many parameters");
    TSBinding *param = NULL;
    if (id && p->tok.kind == TS_WORD) {
        param = simple_declare(p, TS_VALUE);
        if (!param) return -1;
    }
    simple_at(p, pos);
    int type = simple_annotation(p);
    if (type < 0) return -1;
    if (!type) {
        p->out->implicit_any_count++;
        type = TS_ANY;
        sig->flexible = 1;
    }
    if (simple_is(p, "=")) sig->flexible = 1;
    if (param) param->type = type;
    sig->args[sig->argc++] = type;
    return 0;
}

static int simple_end_function(TSParser *p, TSFunction *f)
{
    if (!f->inferred && f->result && f->result != TS_VOID && f->result != TS_ANY)
        return simple_mismatch(p, "return type mismatch");
    if (!f->result) {
        /* Unannotated JS calls can observe undefined, including when a
           function falls through. An explicit void result stays checked. */
        f->binding->type = f->inferred && f->inferred != TS_VOID ? f->inferred : TS_ANY;
    }
    p->count = f->count;
    p->scope = f->scope;
    p->owner = f->owner;
    p->receiver = f->receiver;
    p->phase = f->phase;
    p->function_depth--;
    return 0;
}

static int simple_variable(TSParser *p, int kind, const char *pos)
{
    TSBinding *b = NULL;
    if (p->tok.kind == TS_WORD) {
        b = simple_declare(p, kind);
        if (!b) return -1;
    }
    simple_at(p, pos);
    int type = simple_annotation(p);
    if (type < 0) return -1;
    int value = simple_take(p, "=") ? simple_infer(p, 0) : TS_ANY;
    if (value < 0) return -1;
    if (value == TS_VOID || (type && !simple_matches(p, type, value)))
        return simple_mismatch(p, "initializer type mismatch");
    if (!b) return 0;
    b->type = type ? type : value & ~TS_FRESH;
    if (b->type == TS_ANY || (!p->owner && p->function_depth)) return 0;
    return ts_add_local(p->ctx, p->out, p->owner, b->name.text, b->name.size,
                        simple_category(b->type));
}

static int simple_visit(void *opaque, WhaleTypeEvent event, const char *start,
                        const char **end, int scope)
{
    TSParser *p = opaque;
    TSFunction *f = p->function_depth ? &p->functions[p->function_depth - 1] : NULL;
    if (event == WTS_LEAVE_SCOPE) {
        while (p->count > p->scope && p->scopes[p->count - 1] == scope) p->count--;
        return 0;
    }
    if (event == WTS_MODULE) {
        p->needs_module = 1;
        return -1;
    }
    p->lexical = scope;
    p->erased = NULL;
    simple_at(p, start ? start : *end);
    int rc = 0;
    switch (event) {
    case WTS_ALIAS:
        rc = simple_alias(p);
        break;
    case WTS_CLASS:
        rc = simple_begin_class(p, start, *end);
        break;
    case WTS_FIELD:
    case WTS_METHOD:
        rc = simple_field(p, event == WTS_METHOD, start, *end);
        break;
    case WTS_END_CLASS:
        rc = simple_end_class(p);
        break;
    case WTS_FUNCTION:
    case WTS_EXPRESSION_FUNCTION:
        rc = simple_begin_function(p, event == WTS_EXPRESSION_FUNCTION, start);
        break;
    case WTS_PATTERN:
    case WTS_PARAMETER:
        rc = simple_parameter(p, f, start, *end);
        break;
    case WTS_RESULT:
        f->result = simple_result_type(p);
        if (f->result < 0) return -1;
        /* JS functions with no named parameters can read arguments. */
        if (!f->result && !p->signatures[f->binding->signature].argc)
            p->signatures[f->binding->signature].flexible = 1;
        if (f->result) f->binding->type = f->result;
        if (f->binding->name.size) rc = simple_hint(p, f->binding);
        break;
    case WTS_RETURN: {
        int type = start ? simple_infer(p, 0) : TS_VOID;
        if (type < 0) return -1;
        if (f->result && !simple_matches(p, f->result, type))
            return simple_mismatch(p, "return type mismatch");
        type &= ~TS_FRESH;
        f->inferred = !f->inferred || f->inferred == type ? type : TS_ANY;
        if (!f->result) f->binding->type = f->inferred;
        break;
    }
    case WTS_END_FUNCTION:
        rc = simple_end_function(p, f);
        break;
    case WTS_CONST:
    case WTS_VARIABLE:
        rc = simple_variable(p, event == WTS_CONST ? TS_CONST_VALUE : TS_VALUE, *end);
        break;
    case WTS_EXPRESSION:
        rc = simple_infer(p, 1);
        break;
    case WTS_LEAVE_SCOPE:
    case WTS_MODULE:
        break;
    }
    if (p->erased) *end = p->erased;
    return rc < 0 || JS_HasException(p->ctx) ? -1 : 0;
}
