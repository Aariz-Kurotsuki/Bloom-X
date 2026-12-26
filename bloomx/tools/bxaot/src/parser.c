/* parser.c — recursive-descent parser for the bxaot Bloom-X subset. */
#include "bxaot.h"

typedef struct {
    const Token *t;
    int n, p;
    const char *file;
} Parser;

static const Token *peek(Parser *P) { return &P->t[P->p < P->n ? P->p : P->n - 1]; }
static const Token *advance(Parser *P) {
    const Token *t = peek(P);
    if (t->kind != TK_EOF) P->p++;
    return t;
}
static int accept(Parser *P, TokKind k) {
    if (peek(P)->kind == k) { P->p++; return 1; }
    return 0;
}
static const Token *expect(Parser *P, TokKind k, const char *what) {
    if (peek(P)->kind != k)
        die_compile(P->file, peek(P)->line, "expected %s", what);
    return advance(P);
}
static void skip_nl(Parser *P) { while (peek(P)->kind == TK_NL) P->p++; }

static Expr *new_expr(ExprKind k, int line) {
    Expr *e = xcalloc(1, sizeof(Expr));
    e->kind = k; e->line = line;
    return e;
}
static Stmt *new_stmt(StmtKind k, int line) {
    Stmt *s = xcalloc(1, sizeof(Stmt));
    s->kind = k; s->line = line;
    return s;
}

static Type parse_type(Parser *P, int *ok) {
    const Token *t = peek(P);
    *ok = 1;
    if (t->kind == TK_IDENT) {
        if (!strcmp(t->sval, "int")) { advance(P); return TY_INT; }
        if (!strcmp(t->sval, "bool")) { advance(P); return TY_BOOL; }
        if (!strcmp(t->sval, "str")) { advance(P); return TY_STR; }
        if (!strcmp(t->sval, "list")) { advance(P); return TY_LIST; }
    }
    *ok = 0;
    return TY_INT;
}

static Expr *parse_expr(Parser *P);
static void parse_block(Parser *P, Stmt ***out_body, int *out_n);

/* postfix := primary { '[' expr ']' } */
static Expr *parse_postfix(Parser *P) {
    const Token *t = peek(P);
    Expr *e = NULL;
    if (t->kind == TK_INT) {
        advance(P);
        if (t->int_min_mag)
            die_compile(P->file, t->line, "integer literal 9223372036854775808 is only valid after unary '-'");
        e = new_expr(EX_INT, t->line);
        e->u.ival = t->ival;
    } else if (t->kind == TK_STR) {
        advance(P);
        e = new_expr(EX_STR, t->line);
        e->u.str.len = t->slen;
        e->u.str.data = xmalloc(t->slen + 1);
        if (t->slen) memcpy(e->u.str.data, t->sval, t->slen);
        e->u.str.data[t->slen] = 0;
        e->u.str.dlabel = -1;
    } else if (t->kind == TK_TRUE || t->kind == TK_FALSE) {
        advance(P);
        e = new_expr(EX_BOOL, t->line);
        e->u.bval = (t->kind == TK_TRUE);
    } else if (t->kind == TK_LPAREN) {
        advance(P);
        e = parse_expr(P);
        expect(P, TK_RPAREN, "')'");
    } else if (t->kind == TK_SLASH_BRACKET) {
        advance(P);
        e = new_expr(EX_LIST, t->line);
        int cap = 0;
        if (peek(P)->kind != TK_RBRACKET) {
            for (;;) {
                if (e->u.list.n == cap) {
                    cap = cap ? cap * 2 : 8;
                    e->u.list.items = xrealloc(e->u.list.items, (size_t)cap * sizeof(Expr *));
                }
                e->u.list.items[e->u.list.n++] = parse_expr(P);
                if (!accept(P, TK_COMMA)) break;
                if (peek(P)->kind == TK_RBRACKET) break;
            }
        }
        expect(P, TK_RBRACKET, "']' to close list literal");
    } else if (t->kind == TK_IDENT) {
        advance(P);
        if (peek(P)->kind == TK_LPAREN) {
            advance(P);
            e = new_expr(EX_CALL, t->line);
            e->u.call.name = xstrdup(t->sval);
            int cap = 0;
            if (peek(P)->kind != TK_RPAREN) {
                for (;;) {
                    if (e->u.call.nargs == cap) {
                        cap = cap ? cap * 2 : 4;
                        e->u.call.args = xrealloc(e->u.call.args, (size_t)cap * sizeof(Expr *));
                    }
                    e->u.call.args[e->u.call.nargs++] = parse_expr(P);
                    if (!accept(P, TK_COMMA)) break;
                }
            }
            expect(P, TK_RPAREN, "')' after function arguments");
        } else {
            e = new_expr(EX_VAR, t->line);
            e->u.var.name = xstrdup(t->sval);
            e->u.var.slot = -1;
        }
    } else {
        die_compile(P->file, t->line, "expected expression");
    }
    for (;;) {
        if (peek(P)->kind == TK_LBRACKET) {
            const Token *lb = advance(P);
            if (peek(P)->kind == TK_RBRACKET)
                die_compile(P->file, lb->line, "empty index in expression");
            Expr *ix = new_expr(EX_INDEX, lb->line);
            ix->u.index.obj = e;
            ix->u.index.idx = parse_expr(P);
            expect(P, TK_RBRACKET, "']' after index");
            e = ix;
        } else {
            break;
        }
    }
    return e;
}

static Expr *parse_unary(Parser *P) {
    const Token *t = peek(P);
    if (t->kind == TK_MINUS) {
        advance(P);
        if (peek(P)->kind == TK_INT) {
            const Token *lit = advance(P);
            Expr *e = new_expr(EX_INT, t->line);
            if (lit->int_min_mag) e->u.ival = INT64_MIN;
            else e->u.ival = -lit->ival;
            return e;
        }
        Expr *e = new_expr(EX_UNARY, t->line);
        e->u.unary.op = TK_MINUS;
        e->u.unary.a = parse_unary(P);
        return e;
    }
    return parse_postfix(P);
}

static Expr *parse_mul(Parser *P) {
    Expr *a = parse_unary(P);
    while (peek(P)->kind == TK_STAR || peek(P)->kind == TK_SLASH || peek(P)->kind == TK_PERCENT) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_BINARY, op->line);
        e->u.binary.op = op->kind; e->u.binary.a = a; e->u.binary.b = parse_unary(P);
        a = e;
    }
    return a;
}
static Expr *parse_add(Parser *P) {
    Expr *a = parse_mul(P);
    while (peek(P)->kind == TK_PLUS || peek(P)->kind == TK_MINUS) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_BINARY, op->line);
        e->u.binary.op = op->kind; e->u.binary.a = a; e->u.binary.b = parse_mul(P);
        a = e;
    }
    return a;
}
static int is_cmp(TokKind k) {
    return k == TK_LT || k == TK_GT || k == TK_LE || k == TK_GE ||
           k == TK_EQEQ || k == TK_NEQ;
}
static Expr *parse_cmp(Parser *P) {
    Expr *a = parse_add(P);
    if (is_cmp(peek(P)->kind)) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_BINARY, op->line);
        e->u.binary.op = op->kind; e->u.binary.a = a; e->u.binary.b = parse_add(P);
        a = e;
        if (is_cmp(peek(P)->kind))
            die_compile(P->file, peek(P)->line, "comparisons do not chain like 'a <| b <| c'");
    }
    return a;
}
static Expr *parse_not(Parser *P) {
    if (peek(P)->kind == TK_NOT) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_UNARY, op->line);
        e->u.unary.op = TK_NOT; e->u.unary.a = parse_not(P);
        return e;
    }
    return parse_cmp(P);
}
static Expr *parse_and(Parser *P) {
    Expr *a = parse_not(P);
    while (peek(P)->kind == TK_AND) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_BINARY, op->line);
        e->u.binary.op = TK_AND; e->u.binary.a = a; e->u.binary.b = parse_not(P);
        a = e;
    }
    return a;
}
static Expr *parse_expr(Parser *P) {
    Expr *a = parse_and(P);
    while (peek(P)->kind == TK_OR) {
        const Token *op = advance(P);
        Expr *e = new_expr(EX_BINARY, op->line);
        e->u.binary.op = TK_OR; e->u.binary.a = a; e->u.binary.b = parse_and(P);
        a = e;
    }
    return a;
}

static void parse_block(Parser *P, Stmt ***out_body, int *out_n) {
    expect(P, TK_LBRACKET, "'[' to open block");
    Stmt **body = NULL;
    int n = 0, cap = 0;
    for (;;) {
        skip_nl(P);
        if (peek(P)->kind == TK_RBRACKET) { advance(P); break; }
        if (peek(P)->kind == TK_EOF)
            die_compile(P->file, peek(P)->line, "unterminated block: expected ']'");
        if (peek(P)->kind == TK_FUNC)
            die_compile(P->file, peek(P)->line, "nested function definitions are not supported by bxaot");
        Stmt *s = NULL;
        extern Stmt *parse_statement(Parser *P);
        s = parse_statement(P);
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            body = xrealloc(body, (size_t)cap * sizeof(Stmt *));
        }
        body[n++] = s;
    }
    *out_body = body; *out_n = n;
}

Stmt *parse_statement(Parser *P) {
    const Token *t = peek(P);
    switch (t->kind) {
        case TK_LETX: {
            advance(P);
            const Token *name = expect(P, TK_IDENT, "variable name after 'letx'");
            if (strchr(name->sval, '.'))
                die_compile(P->file, name->line, "invalid variable name '%s'", name->sval);
            expect(P, TK_COLON, "':' after variable name");
            Stmt *s = new_stmt(ST_LET, t->line);
            s->u.let.name = xstrdup(name->sval);
            s->u.let.e = parse_expr(P);
            s->u.let.slot = -1;
            return s;
        }
        case TK_IF: {
            advance(P);
            Stmt *s = new_stmt(ST_IF, t->line);
            int cap = 0;
            for (;;) {
                if (s->u.ifs.nbr == cap) {
                    cap = cap ? cap * 2 : 4;
                    s->u.ifs.conds = xrealloc(s->u.ifs.conds, (size_t)cap * sizeof(Expr *));
                    s->u.ifs.bodies = xrealloc(s->u.ifs.bodies, (size_t)cap * sizeof(Stmt **));
                    s->u.ifs.nbodies = xrealloc(s->u.ifs.nbodies, (size_t)cap * sizeof(int));
                }
                Expr *cond = parse_expr(P);
                expect(P, TK_COLON, "':' after if condition");
                Stmt **body; int n;
                parse_block(P, &body, &n);
                s->u.ifs.conds[s->u.ifs.nbr] = cond;
                s->u.ifs.bodies[s->u.ifs.nbr] = body;
                s->u.ifs.nbodies[s->u.ifs.nbr] = n;
                s->u.ifs.nbr++;
                int save = P->p;
                skip_nl(P);
                if (accept(P, TK_ELIF)) continue;
                if (accept(P, TK_ELSE)) {
                    expect(P, TK_COLON, "':' after else");
                    parse_block(P, &s->u.ifs.else_body, &s->u.ifs.else_n);
                } else {
                    (void)save;
                }
                break;
            }
            return s;
        }
        case TK_CYCLE: {
            advance(P);
            if (accept(P, TK_WHILE)) {
                Stmt *s = new_stmt(ST_WHILE, t->line);
                s->u.whiles.cond = parse_expr(P);
                expect(P, TK_COLON, "':' after while condition");
                parse_block(P, &s->u.whiles.body, &s->u.whiles.n);
                return s;
            }
            if (accept(P, TK_EACH)) {
                Stmt *s = new_stmt(ST_EACH, t->line);
                const Token *a = expect(P, TK_IDENT, "loop variable after 'each'");
                const Token *b = NULL;
                if (accept(P, TK_COMMA)) b = expect(P, TK_IDENT, "second loop variable after ','");
                expect(P, TK_IN, "'in' in cycle each");
                s->u.each.list = parse_expr(P);
                expect(P, TK_COLON, "':' after cycle each list");
                if (b) {
                    if (strchr(a->sval, '.') || strchr(b->sval, '.'))
                        die_compile(P->file, a->line, "invalid loop variable name");
                    s->u.each.iname = xstrdup(a->sval);   /* index */
                    s->u.each.vname = xstrdup(b->sval);   /* value */
                } else {
                    if (strchr(a->sval, '.'))
                        die_compile(P->file, a->line, "invalid loop variable name");
                    s->u.each.vname = xstrdup(a->sval);
                    s->u.each.iname = NULL;
                }
                s->u.each.vslot = -1; s->u.each.islot = -1;
                parse_block(P, &s->u.each.body, &s->u.each.n);
                return s;
            }
            Stmt *s = new_stmt(ST_CYCLE_N, t->line);
            s->u.cyclen.count = parse_expr(P);
            expect(P, TK_COLON, "':' after cycle count");
            parse_block(P, &s->u.cyclen.body, &s->u.cyclen.n);
            return s;
        }
        case TK_BREAK: advance(P); return new_stmt(ST_BREAK, t->line);
        case TK_CONTINUE: advance(P); return new_stmt(ST_CONTINUE, t->line);
        case TK_RETURN: {
            advance(P);
            Stmt *s = new_stmt(ST_RETURN, t->line);
            s->u.ret.e = parse_expr(P);
            return s;
        }
        default: {
            Expr *e = parse_expr(P);
            if (accept(P, TK_ASSIGN)) {
                Expr *rhs = parse_expr(P);
                if (e->kind == EX_VAR) {
                    Stmt *s = new_stmt(ST_ASSIGN, t->line);
                    s->u.assign.name = xstrdup(e->u.var.name);
                    s->u.assign.e = rhs;
                    s->u.assign.slot = -1;
                    return s;
                }
                if (e->kind == EX_INDEX && e->u.index.obj->kind == EX_VAR) {
                    Stmt *s = new_stmt(ST_INDEX_ASSIGN, t->line);
                    s->u.iset.base = e->u.index.obj;
                    s->u.iset.idx = e->u.index.idx;
                    s->u.iset.val = rhs;
                    return s;
                }
                die_compile(P->file, t->line, "invalid assignment target");
            }
            Stmt *s = new_stmt(ST_EXPR, t->line);
            s->u.expr.e = e;
            return s;
        }
    }
}

static Func *parse_function(Parser *P) {
    const Token *kw = expect(P, TK_FUNC, "'func'");
    const Token *name = expect(P, TK_IDENT, "function name");
    if (strchr(name->sval, '.'))
        die_compile(P->file, name->line, "invalid function name '%s'", name->sval);
    expect(P, TK_LPAREN, "'(' after function name");
    Func *f = xcalloc(1, sizeof(Func));
    f->name = xstrdup(name->sval);
    f->line = kw->line;
    int cap = 0;
    if (peek(P)->kind != TK_RPAREN) {
        for (;;) {
            const Token *pn = expect(P, TK_IDENT, "parameter name");
            if (strchr(pn->sval, '.'))
                die_compile(P->file, pn->line, "invalid parameter name '%s'", pn->sval);
            expect(P, TK_COLON, "type annotation ':' after parameter name");
            int ok = 0;
            Type ty = parse_type(P, &ok);
            if (!ok)
                die_compile(P->file, peek(P)->line,
                            "expected parameter type int, bool, str or list");
            if (f->nparams == cap) {
                cap = cap ? cap * 2 : 4;
                f->params = xrealloc(f->params, (size_t)cap * sizeof(Param));
            }
            Param *pm = &f->params[f->nparams++];
            pm->name = xstrdup(pn->sval); pm->ty = ty; pm->line = pn->line; pm->slot = -1;
            if (!accept(P, TK_COMMA)) break;
        }
    }
    expect(P, TK_RPAREN, "')' after parameters");
    f->ret = TY_VOID;
    if (accept(P, TK_ARROW)) {
        int ok = 0;
        f->ret = parse_type(P, &ok);
        if (!ok || f->ret == TY_VOID)
            die_compile(P->file, peek(P)->line, "expected return type int, bool, str or list");
    }
    expect(P, TK_COLON, "':' after function signature");
    parse_block(P, &f->body, &f->nbody);
    if (f->nparams > 6)
        die_compile(P->file, f->line, "bxaot supports at most 6 parameters per function");
    return f;
}

Program *parse_program(const TokenList *tl) {
    Parser P = { tl->toks, tl->n, 0, tl->file };
    Program *prog = xcalloc(1, sizeof(Program));
    prog->file = tl->file;
    Func *script = xcalloc(1, sizeof(Func));
    script->name = xstrdup("<script>");
    script->is_script = 1;
    script->ret = TY_INT;
    int cap_funcs = 0, cap_body = 0;
    for (;;) {
        skip_nl(&P);
        if (peek(&P)->kind == TK_EOF) break;
        if (peek(&P)->kind == TK_FUNC) {
            Func *f = parse_function(&P);
            if (prog->nfuncs == cap_funcs) {
                cap_funcs = cap_funcs ? cap_funcs * 2 : 8;
                prog->funcs = xrealloc(prog->funcs, (size_t)cap_funcs * sizeof(Func *));
            }
            prog->funcs[prog->nfuncs++] = f;
        } else {
            Stmt *s = parse_statement(&P);
            if (script->nbody == cap_body) {
                cap_body = cap_body ? cap_body * 2 : 16;
                script->body = xrealloc(script->body, (size_t)cap_body * sizeof(Stmt *));
            }
            script->body[script->nbody++] = s;
        }
    }
    prog->script = script;
    return prog;
}
