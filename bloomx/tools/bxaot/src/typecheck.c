/* typecheck.c — static type checking and slot allocation for bxaot.
 *
 * The subset is statically typed: every expression gets a type, all
 * operations are checked at compile time and every local variable (and
 * parameter / loop variable) is assigned a fixed stack slot in its function.
 * This is what lets the code generator emit untyped 64-bit slots without
 * runtime type tags.
 */
#include "bxaot.h"

typedef struct { const char *name; Type ty; int slot; } Local;

typedef struct {
    Program *prog;
    Func *fn;
    Local *locals;
    int nlocals, cap;
    int loop_depth;
    const char *file;
} TC;

static Type check_expr(TC *T, Expr *e);
static void check_block(TC *T, Stmt **body, int n);

static int add_local(TC *T, const char *name, Type ty, int line) {
    if (T->nlocals == T->cap) {
        T->cap = T->cap ? T->cap * 2 : 16;
        T->locals = xrealloc(T->locals, (size_t)T->cap * sizeof(Local));
    }
    int slot = T->fn->nlocals++;
    T->locals[T->nlocals].name = name;
    T->locals[T->nlocals].ty = ty;
    T->locals[T->nlocals].slot = slot;
    T->nlocals++;
    (void)line;
    return slot;
}

static Local *find_local(TC *T, const char *name) {
    for (int i = T->nlocals - 1; i >= 0; i--)
        if (!strcmp(T->locals[i].name, name)) return &T->locals[i];
    return NULL;
}

static Func *find_func(Program *prog, const char *name) {
    for (int i = 0; i < prog->nfuncs; i++)
        if (!strcmp(prog->funcs[i]->name, name)) return prog->funcs[i];
    return NULL;
}

/* Check a call expression; sets e->u.call.fn / .bi and returns its type. */
static Type check_call(TC *T, Expr *e) {
    Expr **args = e->u.call.args;
    int n = e->u.call.nargs;
    const char *name = e->u.call.name;
    Builtin bi = BI_NONE;

    if (!strcmp(name, "write")) bi = BI_WRITE;
    else if (!strcmp(name, "str.len")) bi = BI_STR_LEN;
    else if (!strcmp(name, "str.bytes")) bi = BI_STR_BYTES;
    else if (!strcmp(name, "str.char")) bi = BI_STR_CHAR;
    else if (!strcmp(name, "list.len")) bi = BI_LIST_LEN;
    else if (!strcmp(name, "list.push")) bi = BI_LIST_PUSH;
    else if (!strcmp(name, "list.pop")) bi = BI_LIST_POP;

    if (bi != BI_NONE) {
        e->u.call.bi = bi;
        switch (bi) {
            case BI_WRITE:
                for (int i = 0; i < n; i++) {
                    Type t = check_expr(T, args[i]);
                    if (t == TY_VOID)
                        die_compile(T->file, args[i]->line, "cannot write a void expression");
                }
                return TY_VOID;
            case BI_STR_LEN: case BI_STR_BYTES:
                if (n != 1) die_compile(T->file, e->line, "%s() takes 1 argument", name);
                if (check_expr(T, args[0]) != TY_STR)
                    die_compile(T->file, args[0]->line, "%s() expects a str", name);
                return TY_INT;
            case BI_STR_CHAR:
                if (n != 2) die_compile(T->file, e->line, "str.char() takes 2 arguments");
                if (check_expr(T, args[0]) != TY_STR)
                    die_compile(T->file, args[0]->line, "str.char() expects a str as first argument");
                if (check_expr(T, args[1]) != TY_INT)
                    die_compile(T->file, args[1]->line, "str.char() expects an int index");
                return TY_STR;
            case BI_LIST_LEN:
                if (n != 1) die_compile(T->file, e->line, "list.len() takes 1 argument");
                if (check_expr(T, args[0]) != TY_LIST)
                    die_compile(T->file, args[0]->line, "list.len() expects a list");
                return TY_INT;
            case BI_LIST_PUSH:
                if (n != 2) die_compile(T->file, e->line, "list.push() takes 2 arguments");
                if (args[0]->kind != EX_VAR)
                    die_compile(T->file, args[0]->line, "list.push() needs a list variable as its first argument");
                if (check_expr(T, args[0]) != TY_LIST)
                    die_compile(T->file, args[0]->line, "list.push() expects a list variable");
                if (check_expr(T, args[1]) != TY_INT)
                    die_compile(T->file, args[1]->line, "list.push() expects an int value");
                return TY_VOID;
            case BI_LIST_POP:
                if (n != 1) die_compile(T->file, e->line, "list.pop() takes 1 argument");
                if (args[0]->kind != EX_VAR)
                    die_compile(T->file, args[0]->line, "list.pop() needs a list variable");
                if (check_expr(T, args[0]) != TY_LIST)
                    die_compile(T->file, args[0]->line, "list.pop() expects a list variable");
                return TY_INT;
            default: break;
        }
    }

    Func *f = find_func(T->prog, name);
    if (!f)
        die_compile(T->file, e->line,
                    "unknown function '%s' (built-ins: write, str.len, str.bytes, str.char, list.len, list.push, list.pop)",
                    name);
    if (n != f->nparams)
        die_compile(T->file, e->line, "function '%s' expects %d argument(s), got %d",
                    name, f->nparams, n);
    for (int i = 0; i < n; i++) {
        Type at = check_expr(T, args[i]);
        if (at != f->params[i].ty)
            die_compile(T->file, args[i]->line,
                        "argument %d to '%s': expected %s, got %s",
                        i + 1, name, type_name(f->params[i].ty), type_name(at));
    }
    e->u.call.fn = f;
    return f->ret;
}

static Type check_expr(TC *T, Expr *e) {
    switch (e->kind) {
        case EX_INT: e->ty = TY_INT; break;
        case EX_STR: e->ty = TY_STR; break;
        case EX_BOOL: e->ty = TY_BOOL; break;
        case EX_VAR: {
            Local *l = find_local(T, e->u.var.name);
            if (!l) {
                if (T->fn->is_script)
                    die_compile(T->file, e->line,
                                "undeclared variable '%s' (declare it first with 'letx %s: ...')",
                                e->u.var.name, e->u.var.name);
                die_compile(T->file, e->line,
                            "undeclared variable '%s' (bxaot functions only see parameters and their own locals; top-level variables are not globals)",
                            e->u.var.name);
            }
            e->u.var.slot = l->slot;
            e->u.var.vty = l->ty;
            e->ty = l->ty;
            break;
        }
        case EX_LIST:
            for (int i = 0; i < e->u.list.n; i++) {
                Type t = check_expr(T, e->u.list.items[i]);
                if (t != TY_INT)
                    die_compile(T->file, e->u.list.items[i]->line,
                                "list literal elements must be int in bxaot (got %s)", type_name(t));
            }
            e->ty = TY_LIST;
            break;
        case EX_INDEX: {
            Type o = check_expr(T, e->u.index.obj);
            if (o != TY_LIST && o != TY_STR)
                die_compile(T->file, e->line, "indexing works on list and str, not %s", type_name(o));
            if (check_expr(T, e->u.index.idx) != TY_INT)
                die_compile(T->file, e->u.index.idx->line, "index must be an int");
            e->ty = (o == TY_LIST) ? TY_INT : TY_STR;
            break;
        }
        case EX_UNARY: {
            Type a = check_expr(T, e->u.unary.a);
            if (e->u.unary.op == TK_MINUS) {
                if (a != TY_INT) die_compile(T->file, e->line, "unary '-' expects an int");
                e->ty = TY_INT;
            } else { /* not */
                if (a == TY_VOID) die_compile(T->file, e->line, "'not' expects a value");
                e->ty = TY_BOOL;
            }
            break;
        }
        case EX_BINARY: {
            TokKind op = e->u.binary.op;
            Type a = check_expr(T, e->u.binary.a);
            Type b = check_expr(T, e->u.binary.b);
            if (a == TY_VOID || b == TY_VOID)
                die_compile(T->file, e->line, "void expression cannot be used as an operand");
            if (op == TK_AND || op == TK_OR) {
                if (a != TY_BOOL || b != TY_BOOL)
                    die_compile(T->file, e->line,
                                "'%s' in bxaot requires bool operands (got %s and %s); use explicit comparisons",
                                op == TK_AND ? "and" : "or", type_name(a), type_name(b));
                e->ty = TY_BOOL;
            } else if (op == TK_PLUS) {
                if (a == TY_INT && b == TY_INT) e->ty = TY_INT;
                else if (a == TY_STR && b == TY_STR) e->ty = TY_STR;
                else die_compile(T->file, e->line, "'+' expects int+int or str+str, got %s+%s",
                                 type_name(a), type_name(b));
            } else if (op == TK_MINUS || op == TK_STAR || op == TK_SLASH || op == TK_PERCENT) {
                if (a != TY_INT || b != TY_INT)
                    die_compile(T->file, e->line, "arithmetic expects int operands, got %s and %s",
                                type_name(a), type_name(b));
                e->ty = TY_INT;
            } else if (op == TK_LT || op == TK_GT || op == TK_LE || op == TK_GE) {
                if (a != TY_INT || b != TY_INT)
                    die_compile(T->file, e->line, "ordering comparisons expect int operands, got %s and %s",
                                type_name(a), type_name(b));
                e->ty = TY_BOOL;
            } else if (op == TK_EQEQ || op == TK_NEQ) {
                if (a != b)
                    die_compile(T->file, e->line,
                                "'==' and '!=' require operands of the same type, got %s and %s",
                                type_name(a), type_name(b));
                e->ty = TY_BOOL;
            } else {
                die_compile(T->file, e->line, "unsupported binary operator");
            }
            break;
        }
        case EX_CALL:
            e->ty = check_call(T, e);
            break;
    }
    return e->ty;
}

static void check_stmt(TC *T, Stmt *s) {
    switch (s->kind) {
        case ST_LET: {
            Type t = check_expr(T, s->u.let.e);
            if (t == TY_VOID)
                die_compile(T->file, s->line, "cannot bind a void expression with 'letx'");
            s->u.let.slot = add_local(T, s->u.let.name, t, s->line);
            s->u.let.ty = t;
            break;
        }
        case ST_ASSIGN: {
            Local *l = find_local(T, s->u.assign.name);
            if (!l)
                die_compile(T->file, s->line,
                            "assignment to undeclared variable '%s' (use letx first)", s->u.assign.name);
            Type t = check_expr(T, s->u.assign.e);
            if (t != l->ty)
                die_compile(T->file, s->line, "cannot assign %s to '%s' of type %s",
                            type_name(t), s->u.assign.name, type_name(l->ty));
            s->u.assign.slot = l->slot;
            s->u.assign.ty = l->ty;
            break;
        }
        case ST_INDEX_ASSIGN: {
            if (check_expr(T, s->u.iset.base) != TY_LIST)
                die_compile(T->file, s->line, "indexed assignment needs a list variable");
            if (check_expr(T, s->u.iset.idx) != TY_INT)
                die_compile(T->file, s->u.iset.idx->line, "list index must be an int");
            if (check_expr(T, s->u.iset.val) != TY_INT)
                die_compile(T->file, s->u.iset.val->line,
                            "bxaot list elements are int; cannot assign %s", type_name(s->u.iset.val->ty));
            break;
        }
        case ST_IF: {
            for (int i = 0; i < s->u.ifs.nbr; i++) {
                if (check_expr(T, s->u.ifs.conds[i]) == TY_VOID)
                    die_compile(T->file, s->u.ifs.conds[i]->line, "if condition cannot be void");
                int mark = T->nlocals;
                check_block(T, s->u.ifs.bodies[i], s->u.ifs.nbodies[i]);
                T->nlocals = mark;
            }
            if (s->u.ifs.else_body || s->u.ifs.else_n) {
                int mark = T->nlocals;
                check_block(T, s->u.ifs.else_body, s->u.ifs.else_n);
                T->nlocals = mark;
            }
            break;
        }
        case ST_WHILE: {
            if (check_expr(T, s->u.whiles.cond) == TY_VOID)
                die_compile(T->file, s->line, "cycle while condition cannot be void");
            int mark = T->nlocals;
            T->loop_depth++;
            check_block(T, s->u.whiles.body, s->u.whiles.n);
            T->loop_depth--;
            T->nlocals = mark;
            break;
        }
        case ST_CYCLE_N: {
            if (check_expr(T, s->u.cyclen.count) != TY_INT)
                die_compile(T->file, s->line, "cycle count must be an int");
            int mark = T->nlocals;
            T->loop_depth++;
            check_block(T, s->u.cyclen.body, s->u.cyclen.n);
            T->loop_depth--;
            T->nlocals = mark;
            break;
        }
        case ST_EACH: {
            if (check_expr(T, s->u.each.list) != TY_LIST)
                die_compile(T->file, s->line, "cycle each expects a list");
            int mark = T->nlocals;
            T->loop_depth++;
            if (s->u.each.iname)
                s->u.each.islot = add_local(T, s->u.each.iname, TY_INT, s->line);
            s->u.each.vslot = add_local(T, s->u.each.vname, TY_INT, s->line);
            check_block(T, s->u.each.body, s->u.each.n);
            T->loop_depth--;
            T->nlocals = mark;
            break;
        }
        case ST_BREAK: case ST_CONTINUE:
            if (T->loop_depth == 0)
                die_compile(T->file, s->line, "'%s' outside a loop",
                            s->kind == ST_BREAK ? "break" : "continue");
            break;
        case ST_RETURN: {
            if (T->fn->is_script)
                die_compile(T->file, s->line, "'<~' is only allowed inside a function");
            if (T->fn->ret == TY_VOID)
                die_compile(T->file, s->line, "void function cannot return a value with '<~'");
            Type t = check_expr(T, s->u.ret.e);
            if (t != T->fn->ret)
                die_compile(T->file, s->line, "function '%s' returns %s, got %s",
                            T->fn->name, type_name(T->fn->ret), type_name(t));
            break;
        }
        case ST_EXPR:
            (void)check_expr(T, s->u.expr.e);
            break;
    }
}

static void check_block(TC *T, Stmt **body, int n) {
    for (int i = 0; i < n; i++) check_stmt(T, body[i]);
}

void typecheck_program(Program *prog) {
    /* duplicate function names */
    for (int i = 0; i < prog->nfuncs; i++)
        for (int j = i + 1; j < prog->nfuncs; j++)
            if (!strcmp(prog->funcs[i]->name, prog->funcs[j]->name))
                die_compile(prog->file, prog->funcs[j]->line,
                            "duplicate function '%s' (first defined at line %d)",
                            prog->funcs[j]->name, prog->funcs[i]->line);

    /* check named functions */
    for (int i = 0; i < prog->nfuncs; i++) {
        Func *f = prog->funcs[i];
        TC T = {0};
        T.prog = prog; T.fn = f; T.file = prog->file;
        for (int p = 0; p < f->nparams; p++) {
            if (find_local(&T, f->params[p].name))
                die_compile(prog->file, f->params[p].line,
                            "duplicate parameter '%s' in function '%s'",
                            f->params[p].name, f->name);
            f->params[p].slot = add_local(&T, f->params[p].name, f->params[p].ty, f->params[p].line);
        }
        check_block(&T, f->body, f->nbody);
        xfree(T.locals);
    }
    /* check script (implicit main) */
    {
        Func *f = prog->script;
        TC T = {0};
        T.prog = prog; T.fn = f; T.file = prog->file;
        check_block(&T, f->body, f->nbody);
        xfree(T.locals);
    }
}
