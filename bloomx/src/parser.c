/*
 * bloomx/parser.c
 * Recursive-descent parser: turns a token stream into an AST.
 *
 * Grammar (informal):
 *
 *   program      → skip_newlines statement* EOF
 *   statement    → assign_stmt | func_def
 *                | return_stmt | exit_stmt
 *                | if_stmt   | switch_stmt | loop_stmt
 *                | expr_stmt
 *
 *   block        → '[' statement* ']'
 *
 *   Function parameters (named funcs and lambdas):
 *     param      → IDENT (':' TYPE)? ('=' default_expr)?
 *     Defaults are trailing only; a required param after a default is a
 *     parser error. The AST stores each default in param_defaults[i]
 *     (NULL means the parameter is required).
 *
 *   Expressions follow standard precedence (lowest → highest):
 *     or → and → not → compare → add → mul → unary → postfix → primary
 *
 * Children layout per node type:
 *   NODE_PROGRAM / NODE_BLOCK  : [stmt, stmt, ...]
 *   NODE_ASSIGN                : [value_expr]         str_val = name
 *   NODE_FUNC                  : [block]              param_names/types/defaults,
 *                                                     return_type
 *   NODE_RETURN                : [expr]
 *   NODE_EXIT                  : (no children)
 *   NODE_IF                    : [cond, block, cond, block, ..., else_block?]
 *                                (else_block has no preceding cond)
 *   NODE_SWITCH                : [subject, case_expr, block, ..., else_block?]
 *                                (at least one case required; optional else
 *                                 block last, no preceding case_expr)
 *   NODE_LOOP_TIMES            : [count_expr, block]
 *   NODE_LOOP_WHILE            : [cond_expr,  block]
 *   NODE_LOOP_EACH             : [iter_expr,  block]  str_val = loop variable name
 *   NODE_BINARY_OP             : [left, right]        str_val = operator
 *   NODE_UNARY_OP              : [operand]            str_val = operator
 *   NODE_CALL                  : [arg, arg, ...]      str_val = function name
 *   NODE_INDEX                 : [object, index]
 *   NODE_IDENTIFIER            : (no children)        str_val = name
 *   NODE_INT_LIT               : (no children)        int_val
 *   NODE_FLOAT_LIT             : (no children)        float_val
 *   NODE_STRING_LIT            : (no children)        str_val
 *   NODE_BOOL_LIT              : (no children)        bool_val
 *   NODE_NONE_LIT              : (no children)
 *   NODE_LIST                  : [elem, elem, ...]
 */

#include "parser.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─── Memory helpers ────────────────────────────────────────────────────────── */

/* Every allocation made while a parse is in progress is registered here.
   A successful parse commits ownership to the returned AST / caller; an error
   longjmp leaves the partial parse to parser_free(), which releases all
   registered blocks exactly once. */
static Parser *g_active_parser = NULL;

static void parse_track(Parser *p, void *ptr) {
    if (!p || !ptr) return;
    if (p->alloc_count >= p->alloc_cap) {
        int new_cap = p->alloc_cap ? p->alloc_cap * 2 : 64;
        void **na = (void **)bx_realloc(p->allocs, (size_t)new_cap * sizeof(void *));
        p->allocs = na;
        p->alloc_cap = new_cap;
    }
    p->allocs[p->alloc_count++] = ptr;
}

static void parse_untrack(Parser *p, void *ptr) {
    if (!p || !ptr) return;
    for (int i = 0; i < p->alloc_count; i++) {
        if (p->allocs[i] == ptr) {
            p->allocs[i] = p->allocs[--p->alloc_count];
            return;
        }
    }
}

static void *p_malloc(size_t n) {
    void *r = bx_malloc(n);
    parse_track(g_active_parser, r);
    return r;
}

static void *p_calloc(size_t n, size_t sz) {
    void *r = bx_calloc(n, sz);
    parse_track(g_active_parser, r);
    return r;
}

static void *p_realloc(void *old, size_t n) {
    if (!g_active_parser) {
        void *r = bx_realloc(old, n);
        return r;
    }
    int idx = -1;
    if (old) {
        for (int i = 0; i < g_active_parser->alloc_count; i++) {
            if (g_active_parser->allocs[i] == old) { idx = i; break; }
        }
    }
    void *r = bx_realloc(old, n);
    if (idx >= 0) g_active_parser->allocs[idx] = r;
    else parse_track(g_active_parser, r);
    return r;
}

static void p_free(void *ptr) {
    if (!ptr) return;
    parse_untrack(g_active_parser, ptr);
    free(ptr);
}

static void ptoken_free(Parser *p, Token *t) {
    if (t && t->value) parse_untrack(p, t->value);
    token_free(t);
}

static char *dup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *r = (char *)p_malloc(len + 1);
    memcpy(r, s, len + 1);
    return r;
}

/* ─── ASTNode construction ──────────────────────────────────────────────────── */

static ASTNode *node_new(NodeType type, int line) {
    ASTNode *n = (ASTNode *)p_calloc(1, sizeof(ASTNode));
    n->type = type;
    n->line = line;
    n->col  = 1;
    return n;
}

static ASTNode *node_new_col(NodeType type, int line, int col) {
    ASTNode *n = node_new(type, line);
    n->col = col > 0 ? col : 1;
    return n;
}

static void node_add_child(ASTNode *parent, ASTNode *child) {
    parent->child_count++;
    parent->children = (ASTNode **)p_realloc(
        parent->children,
        (size_t)parent->child_count * sizeof(ASTNode *));
    parent->children[parent->child_count - 1] = child;
}

/* ─── AST destructor ────────────────────────────────────────────────────────── */

void ast_free(ASTNode *n) {
    if (!n) return;
    free(n->str_val);
    free(n->namespace);
    free(n->index_var);
    free(n->return_type);
    for (int i = 0; i < n->param_count; i++) {
        free(n->param_names[i]);
        free(n->param_types[i]);
        if (n->param_defaults) ast_free(n->param_defaults[i]);
    }
    free(n->param_names);
    free(n->param_types);
    free(n->param_defaults);
    for (int i = 0; i < n->child_count; i++)
        ast_free(n->children[i]);
    free(n->children);
    free(n);
}

/* ─── Pretty-printer ────────────────────────────────────────────────────────── */

static const char *node_type_name(NodeType t) {
    switch (t) {
        case NODE_PROGRAM:    return "PROGRAM";
        case NODE_BLOCK:      return "BLOCK";
        case NODE_LET:        return "LET";
        case NODE_ASSIGN:     return "ASSIGN";
        case NODE_FUNC:       return "FUNC";
        case NODE_RETURN:     return "RETURN";
        case NODE_EXIT:       return "EXIT";
        case NODE_IF:         return "IF";
        case NODE_SWITCH:     return "SWITCH";
        case NODE_LOOP_TIMES: return "LOOP_TIMES";
        case NODE_LOOP_WHILE: return "LOOP_WHILE";
        case NODE_LOOP_EACH:  return "LOOP_EACH";
        case NODE_BINARY_OP:  return "BINARY_OP";
        case NODE_UNARY_OP:   return "UNARY_OP";
        case NODE_CALL:       return "CALL";
        case NODE_IDENTIFIER: return "IDENTIFIER";
        case NODE_INDEX:      return "INDEX";
        case NODE_INT_LIT:    return "INT_LIT";
        case NODE_FLOAT_LIT:  return "FLOAT_LIT";
        case NODE_STRING_LIT: return "STRING_LIT";
        case NODE_FSTRING:    return "FSTRING";
        case NODE_BOOL_LIT:   return "BOOL_LIT";
        case NODE_NONE_LIT:   return "NONE_LIT";
        case NODE_LIST:       return "LIST";
        case NODE_MAP_LIT:    return "MAP_LIT";
        case NODE_IMPORT:     return "IMPORT";
        case NODE_SELECTIVE_IMPORT: return "SELECTIVE_IMPORT";
        case NODE_BREAK:      return "BREAK";
        case NODE_CONTINUE:   return "CONTINUE";
        case NODE_PROBE:      return "PROBE";
        case NODE_PROBE_SCOPE:return "PROBE_SCOPE";
        case NODE_PULSE:      return "PULSE";
        case NODE_TRY_CATCH:  return "TRY_CATCH";
        case NODE_LETX:       return "LETX";
        case NODE_PUSH_INTO:  return "PUSH_INTO";
        default:              return "???";
    }
}

void ast_print(const ASTNode *n, int depth) {
    if (!n) return;
    for (int i = 0; i < depth; i++) printf("  ");

    printf("[%s", node_type_name(n->type));

    /* Print the most interesting scalar value */
    switch (n->type) {
        case NODE_ASSIGN:
        case NODE_IDENTIFIER:
        case NODE_STRING_LIT:
        case NODE_BINARY_OP:
        case NODE_UNARY_OP:   printf(" \"%s\"", n->str_val ? n->str_val : ""); break;
        case NODE_CALL:        printf(" %s()", n->str_val ? n->str_val : ""); break;
        case NODE_LOOP_EACH:   printf(" var=%s", n->str_val ? n->str_val : ""); break;
        case NODE_INT_LIT:     printf(" %lld", n->int_val);  break;
        case NODE_FLOAT_LIT:   printf(" %g",   n->float_val); break;
        case NODE_BOOL_LIT:    printf(" %s",   n->bool_val ? "true" : "false"); break;
        case NODE_FUNC: {
            printf(" %s(", n->str_val ? n->str_val : "");
            for (int i = 0; i < n->param_count; i++) {
                printf("%s:%s", n->param_names[i], n->param_types[i]);
                if (i < n->param_count - 1) printf(", ");
            }
            printf(") -> %s", n->return_type ? n->return_type : "void");
            break;
        }
        default: break;
    }

    printf("]  (line %d)\n", n->line);

    for (int i = 0; i < n->child_count; i++)
        ast_print(n->children[i], depth + 1);
}

/* ─── Parser internals ──────────────────────────────────────────────────────── */

/* Forward declarations for the recursive descent. */
static ASTNode *parse_statement(Parser *p);
static ASTNode *parse_block(Parser *p);
static ASTNode *parse_expr(Parser *p);
static ASTNode *parse_nullish(Parser *p);
static ASTNode *parse_compare(Parser *p);

/* Advance: consume lookahead, fetch a new one. Detach lookahead's value
   before lexing so a lexer error longjmp can never leave current and
   lookahead aliasing the same token value. */
static void advance(Parser *p) {
    ptoken_free(p, &p->current);
    p->current   = p->lookahead;
    p->lookahead.type  = TOKEN_EOF;
    p->lookahead.value = NULL;
    p->lookahead.line  = p->current.line;
    p->lookahead.col   = p->current.col;
    p->lookahead = lexer_next_token(p->lexer);
}

/* Check the type of the current token (already consumed). */
static int check(Parser *p, BloomTokenType t) {
    return p->current.type == t;
}

/* Check the lookahead (not yet consumed). */
static int peek_is(Parser *p, BloomTokenType t) {
    return p->lookahead.type == t;
}

/* Consume the current token and advance; error if type doesn't match. */
static Token expect(Parser *p, BloomTokenType t) {
    if (p->current.type != t) {
        p->had_error = 1;
        error_parser(p->current.line, p->current.col,
            "expected '%s', got '%s' (\"%s\")",
            token_type_name(t),
            token_type_name(p->current.type),
            p->current.value);
        /* error_parser longjmps — code below is unreachable on error */
    }
    Token saved = p->current;
    saved.value  = dup(p->current.value);
    advance(p);
    return saved;
}

/* Skip zero or more NEWLINE / blank tokens. */
static void skip_newlines(Parser *p) {
    while (p->current.type == TOKEN_NEWLINE)
        advance(p);
}

/* ─── Parser constructor ────────────────────────────────────────────────────── */

Parser *parser_new(Lexer *l) {
    Parser *p = (Parser *)bx_calloc(1, sizeof(Parser));
    p->lexer = l;
    p->current.type   = TOKEN_EOF;
    p->current.value  = NULL;
    p->lookahead.type = TOKEN_EOF;
    p->lookahead.value = NULL;
    /* Priming is deferred until parsing starts so a lexer error longjmp can
       never leak the Parser from inside parser_new(). */
    p->primed = 0;
    return p;
}

void parser_free(Parser *p) {
    if (!p) return;
    if (p->alloc_count > 0) {
        for (int i = 0; i < p->alloc_count; i++)
            free(p->allocs[i]);
        p->alloc_count = 0;
    }
    free(p->allocs);
    p->allocs = NULL;
    if (g_active_parser == p) g_active_parser = NULL;
    token_free(&p->current);
    token_free(&p->lookahead);
    free(p);
}

static void parser_begin(Parser *p) {
    if (!p->primed) {
        p->current   = lexer_next_token(p->lexer);
        p->lookahead = lexer_next_token(p->lexer);
        p->primed = 1;
    }
    g_active_parser = p;
}

static void parser_commit(Parser *p) {
    free(p->allocs);
    p->allocs = NULL;
    p->alloc_count = 0;
    p->alloc_cap = 0;
    if (g_active_parser == p) g_active_parser = NULL;
}

/* ─── Recursion depth guard ────────────────────────────────────────────────── */

static void parse_depth_enter(Parser *p, int line) {
    if (++p->depth > BX_MAX_PARSE_DEPTH) {
        p->had_error = 1;
        error_parser(line, p->current.col,
            "nesting too deep: max %d levels", BX_MAX_PARSE_DEPTH);
    }
}

static void parse_depth_leave(Parser *p) {
    if (p->depth > 0) p->depth--;
}

/* ─── Block ─────────────────────────────────────────────────────────────────── */

/*
 * block → '[' statement* ']'
 */
static ASTNode *parse_block(Parser *p) {
    skip_newlines(p);
    parse_depth_enter(p, p->current.line);
    int line = p->current.line;
    int col  = p->current.col;
    Token lb = expect(p, TOKEN_LBRACKET);
    ptoken_free(p, &lb);

    ASTNode *block = node_new_col(NODE_BLOCK, line, col);
    skip_newlines(p);

    while (!check(p, TOKEN_RBRACKET) && !check(p, TOKEN_EOF)) {
        ASTNode *stmt = parse_statement(p);
        if (stmt) node_add_child(block, stmt);
        skip_newlines(p);
    }

    Token rb = expect(p, TOKEN_RBRACKET);
    ptoken_free(p, &rb);

    parse_depth_leave(p);
    return block;
}

/* ─── Expressions ───────────────────────────────────────────────────────────── */

static ASTNode *parse_primary(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;

    /* Integer literal */
    if (check(p, TOKEN_NUMBER_INT)) {
        ASTNode *n  = node_new_col(NODE_INT_LIT, line, col);
        n->int_val  = atoll(p->current.value);
        advance(p);
        return n;
    }

    /* Float literal */
    if (check(p, TOKEN_NUMBER_FLOAT)) {
        ASTNode *n   = node_new_col(NODE_FLOAT_LIT, line, col);
        n->float_val = atof(p->current.value);
        advance(p);
        return n;
    }

    /* String literal */
    if (check(p, TOKEN_STRING_LIT)) {
        ASTNode *n = node_new_col(NODE_STRING_LIT, line, col);
        n->str_val = dup(p->current.value);
        advance(p);
        return n;
    }

    /* F-string literal */
    if (check(p, TOKEN_FSTRING)) {
        ASTNode *n = node_new_col(NODE_FSTRING, line, col);
        n->str_val = dup(p->current.value);
        advance(p);
        return n;
    }

    /* true / false */
    if (check(p, TOKEN_TRUE)) {
        ASTNode *n = node_new_col(NODE_BOOL_LIT, line, col);
        n->bool_val = 1;
        advance(p);
        return n;
    }
    if (check(p, TOKEN_FALSE)) {
        ASTNode *n = node_new_col(NODE_BOOL_LIT, line, col);
        n->bool_val = 0;
        advance(p);
        return n;
    }

    /* none */
    if (check(p, TOKEN_NONE)) {
        advance(p);
        return node_new_col(NODE_NONE_LIT, line, col);
    }

    /* List literal  /[ expr, expr, ... ] */
    if (check(p, TOKEN_SLASH_PREFIX)) {
        advance(p); /* consume '/[' prefix token */
        Token lb = expect(p, TOKEN_LBRACKET);
        ptoken_free(p, &lb);
        ASTNode *list = node_new_col(NODE_LIST, line, col);
        while (!check(p, TOKEN_RBRACKET) && !check(p, TOKEN_EOF)) {
            node_add_child(list, parse_expr(p));
            if (check(p, TOKEN_COMMA)) {
                advance(p);
                /* Allow trailing comma: if next token is RBRACKET, exit loop */
                if (check(p, TOKEN_RBRACKET)) break;
            } else {
                break;
            }
        }
        Token rb = expect(p, TOKEN_RBRACKET);
        ptoken_free(p, &rb);
        return list;
    }

    /* Map literal #{ "k": expr, ... }
       Newlines are allowed anywhere whitespace is: after `#{`, after `:`,
       after a value, after a comma, and before `}` (bug-fix: multi-line
       map literals used to fail with "expected 'STRING_LIT', got 'NEWLINE'"). */
    if (check(p, TOKEN_HASH)) {
        advance(p); /* consume '#' */
        Token lb = expect(p, TOKEN_LBRACE);
        ptoken_free(p, &lb);
        ASTNode *map = node_new_col(NODE_MAP_LIT, line, col);
        skip_newlines(p);
        while (!check(p, TOKEN_RBRACE) && !check(p, TOKEN_EOF)) {
            Token key = expect(p, TOKEN_STRING_LIT);
            ASTNode *k = node_new_col(NODE_STRING_LIT, key.line, key.col);
            k->str_val = dup(key.value);
            ptoken_free(p, &key);
            Token colon = expect(p, TOKEN_COLON);
            ptoken_free(p, &colon);
            skip_newlines(p);
            ASTNode *v = parse_expr(p);
            node_add_child(map, k);
            node_add_child(map, v);
            skip_newlines(p);
            if (check(p, TOKEN_COMMA)) {
                advance(p);
                skip_newlines(p);
                if (check(p, TOKEN_RBRACE)) break;
            } else {
                break;
            }
        }
        Token rb = expect(p, TOKEN_RBRACE);
        ptoken_free(p, &rb);
        return map;
    }

    /* '[' starts a block in v2, not an expression literal. */
    if (check(p, TOKEN_LBRACKET)) {
        error_parser(p->current.line, p->current.col,
            "unexpected '[' in expression (use '/[' for list literals)");
        return node_new_col(NODE_NONE_LIT, line, col);
    }

    /* Grouped expression  ( expr )  or  (expr) :> target  or  (expr, expr) :> target */
    if (check(p, TOKEN_LPAREN)) {
        advance(p);
        ASTNode *first = parse_expr(p);
        /* Check for comma-separated values (for :> operator with key+val or item+index) */
        if (check(p, TOKEN_COMMA)) {
            ASTNode *list_node = node_new_col(NODE_LIST, line, col);
            node_add_child(list_node, first);
            while (check(p, TOKEN_COMMA)) {
                advance(p);
                node_add_child(list_node, parse_expr(p));
            }
            Token rp = expect(p, TOKEN_RPAREN);
            ptoken_free(p, &rp);
            if (check(p, TOKEN_PUSH_INTO)) {
                advance(p);
                ASTNode *pi = node_new_col(NODE_PUSH_INTO, line, col);
                for (int i = 0; i < list_node->child_count; i++) {
                    node_add_child(pi, list_node->children[i]);
                    list_node->children[i] = NULL;
                }
                list_node->child_count = 0;
                p_free(list_node->children);
                p_free(list_node);
                Token target = expect(p, TOKEN_IDENTIFIER);
                pi->str_val = dup(target.value);
                ptoken_free(p, &target);
                return pi;
            }
            error_parser(line, p->current.col,
                "unexpected ',' in parenthesized expression");
            return node_new_col(NODE_NONE_LIT, line, col); /* unreachable after longjmp */
        }
        Token rp = expect(p, TOKEN_RPAREN);
        ptoken_free(p, &rp);
        if (check(p, TOKEN_PUSH_INTO)) {
            advance(p);
            ASTNode *pi = node_new_col(NODE_PUSH_INTO, line, col);
            node_add_child(pi, first);
            Token target = expect(p, TOKEN_IDENTIFIER);
            pi->str_val = dup(target.value);
            ptoken_free(p, &target);
            return pi;
        }
        return first;
    }

    /* Identifier — might be a bare name or a call.
       Also allow type keywords (str, int, float, bool) as built-in call names. */
    {
        int is_name_tok =
            check(p, TOKEN_IDENTIFIER) ||
            check(p, TOKEN_STR_TYPE) || check(p, TOKEN_INT_TYPE) ||
            check(p, TOKEN_FLOAT_TYPE) || check(p, TOKEN_BOOL_TYPE) ||
            check(p, TOKEN_VOID_TYPE);

        if (is_name_tok) {
            char *name = dup(p->current.value);
            advance(p);

            /* Dotted names for namespaced stdlib: io.time, num.int, list.push, ... */
            while (check(p, TOKEN_DOT)) {
                advance(p); /* consume '.' */
                if (!(check(p, TOKEN_IDENTIFIER) ||
                      check(p, TOKEN_STR_TYPE) || check(p, TOKEN_INT_TYPE) ||
                      check(p, TOKEN_FLOAT_TYPE) || check(p, TOKEN_BOOL_TYPE) ||
                      check(p, TOKEN_VOID_TYPE))) {
                    error_parser(p->current.line, p->current.col,
                        "expected identifier after '.', got '%s'",
                        token_type_name(p->current.type));
                }

                const char *seg = p->current.value;
                size_t a = strlen(name), b = strlen(seg);
                char *joined = (char *)p_malloc(a + 1 + b + 1);
                memcpy(joined, name, a);
                joined[a] = '.';
                memcpy(joined + a + 1, seg, b + 1);
                p_free(name);
                name = joined;
                advance(p); /* consume segment identifier */
            }

            /* Function call: name(...) */
            if (check(p, TOKEN_LPAREN)) {
                advance(p);
                ASTNode *call = node_new_col(NODE_CALL, line, col);
                call->str_val = name;

                while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
                    node_add_child(call, parse_expr(p));
                    if (check(p, TOKEN_COMMA)) advance(p);
                    else break;
                }
                Token rp = expect(p, TOKEN_RPAREN);
                ptoken_free(p, &rp);
                return call;
            }

            /* Bare identifier */
            ASTNode *id = node_new_col(NODE_IDENTIFIER, line, col);
            id->str_val = name;
            return id;
        }
    }

    /* Anonymous/lambda function: func(params) -> type: [ body ] */
    if (check(p, TOKEN_FUNC)) {
        int fline = p->current.line;
        int fcol  = p->current.col;
        advance(p); /* consume 'func' */

        /* Lambda must have '(' immediately — no name */
        if (!check(p, TOKEN_LPAREN)) {
            p->had_error = 1;
            error_parser(p->current.line, p->current.col,
                "anonymous function requires '(' after 'func'");
            return node_new_col(NODE_NONE_LIT, fline, fcol);
        }

        /* Parse parameter list */
        Token lp = expect(p, TOKEN_LPAREN);
        ptoken_free(p, &lp);

        char **pnames = NULL, **ptypes = NULL;
        ASTNode **pdefaults = NULL;
        int    pcount = 0;
        int    seen_default = 0;

        while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
            Token pname = expect(p, TOKEN_IDENTIFIER);
            char *type_str = NULL;

            for (int pi = 0; pi < pcount; pi++) {
                if (strcmp(pnames[pi], pname.value) == 0)
                    error_parser(pname.line, pname.col,
                                 "duplicate parameter '%s'", pname.value);
            }

            if (check(p, TOKEN_COLON)) {
                Token colon = expect(p, TOKEN_COLON);
                ptoken_free(p, &colon);
                if (check(p, TOKEN_COMMA) || check(p, TOKEN_RPAREN) || check(p, TOKEN_EOF)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected parameter type after ':'");
                }
                type_str = dup(p->current.value);
                advance(p);
            } else {
                type_str = dup("any");
            }

            ASTNode *def_expr = NULL;
            if (check(p, TOKEN_EQ)) {
                Token eq = expect(p, TOKEN_EQ);
                ptoken_free(p, &eq);
                if (check(p, TOKEN_COMMA) || check(p, TOKEN_RPAREN) || check(p, TOKEN_EOF)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected default value after '='");
                }
                def_expr = parse_expr(p);
                seen_default = 1;
            } else if (seen_default) {
                error_parser(pname.line, pname.col,
                             "parameter without default follows parameter with default");
            }

            pnames = (char **)p_realloc(pnames, (pcount + 1) * sizeof(char *));
            ptypes = (char **)p_realloc(ptypes, (pcount + 1) * sizeof(char *));
            pdefaults = (ASTNode **)p_realloc(pdefaults, (pcount + 1) * sizeof(ASTNode *));
            pnames[pcount] = dup(pname.value);
            ptypes[pcount] = type_str;
            pdefaults[pcount] = def_expr;
            pcount++;
            ptoken_free(p, &pname);

            if (check(p, TOKEN_COMMA)) advance(p);
            else break;
        }

        Token rp = expect(p, TOKEN_RPAREN);
        ptoken_free(p, &rp);

        char *ret_type = dup("void");
        if (check(p, TOKEN_ARROW)) {
            Token arrow = expect(p, TOKEN_ARROW);
            ptoken_free(p, &arrow);
            p_free(ret_type);
            ret_type = dup(p->current.value);
            advance(p);
        }

        Token colon = expect(p, TOKEN_COLON);
        ptoken_free(p, &colon);

        ASTNode *block = parse_block(p);

        ASTNode *fn = node_new_col(NODE_FUNC, fline, fcol);
        fn->str_val = NULL; /* anonymous */
        fn->param_names = pnames;
        fn->param_types = ptypes;
        fn->param_defaults = pdefaults;
        fn->param_count = pcount;
        fn->return_type = ret_type;
        node_add_child(fn, block);
        return fn;
    }

    /* Error: unexpected token in expression */
    p->had_error = 1;
    error_parser(p->current.line, p->current.col,
        "unexpected token '%s' (\"%s\") in expression",
        token_type_name(p->current.type),
        p->current.value);
    return node_new_col(NODE_NONE_LIT, line, col); /* unreachable after longjmp */
}

/* postfix_expr → primary ('[' expr ']')* */
static ASTNode *parse_postfix(Parser *p) {
    ASTNode *left = parse_primary(p);

    while (check(p, TOKEN_LBRACKET)) {
        int line = p->current.line;
        int col  = p->current.col;
        advance(p);
        ASTNode *idx  = parse_expr(p);
        Token    rb   = expect(p, TOKEN_RBRACKET);
        ptoken_free(p, &rb);

        ASTNode *index_node = node_new_col(NODE_INDEX, line, col);
        node_add_child(index_node, left);
        node_add_child(index_node, idx);
        left = index_node;
    }

    return left;
}

/* not_expr → 'not' not_expr | compare_expr
   `not` binds looser than comparisons: `not a == b` is `not (a == b)`. */
static ASTNode *parse_not(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    ASTNode *n;
    if (check(p, TOKEN_NOT)) {
        /* Only a real `not` counts toward nesting depth; the pass-through to
           compare_expr must not add a level per parenthesized expression. */
        parse_depth_enter(p, line);
        advance(p);
        n = node_new_col(NODE_UNARY_OP, line, col);
        n->str_val = dup("not");
        node_add_child(n, parse_not(p));
        parse_depth_leave(p);
    } else {
        n = parse_compare(p);
    }
    return n;
}

/* unary_expr → '-' unary_expr | postfix_expr */
static ASTNode *parse_unary(Parser *p) {
    int line = p->current.line;
    parse_depth_enter(p, line);

    if (check(p, TOKEN_MINUS)) {
        int col = p->current.col;
        advance(p);
        ASTNode *n = node_new_col(NODE_UNARY_OP, line, col);
        n->str_val = dup("-");
        node_add_child(n, parse_unary(p));
        parse_depth_leave(p);
        return n;
    }

    ASTNode *n = parse_postfix(p);
    parse_depth_leave(p);
    return n;
}

/* mul_expr → unary_expr (('*' | '/' | '%') unary_expr)* */
static ASTNode *parse_mul(Parser *p) {
    ASTNode *left = parse_unary(p);

    while (check(p, TOKEN_STAR) || check(p, TOKEN_SLASH) || check(p, TOKEN_PERCENT)) {
        int   line = p->current.line;
        int   col  = p->current.col;
        char *op   = dup(p->current.value);
        advance(p);

        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = op;
        node_add_child(n, left);
        node_add_child(n, parse_unary(p));
        left = n;
    }
    return left;
}

/* add_expr → mul_expr (('+' | '-') mul_expr)* */
static ASTNode *parse_add(Parser *p) {
    ASTNode *left = parse_mul(p);

    while (check(p, TOKEN_PLUS) || check(p, TOKEN_MINUS)) {
        int   line = p->current.line;
        int   col  = p->current.col;
        char *op   = dup(p->current.value);
        advance(p);

        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = op;
        node_add_child(n, left);
        node_add_child(n, parse_mul(p));
        left = n;
    }
    return left;
}

/* compare_expr → add_expr (('==' | '!=' | '<|' | '|>' | '<=' | '>=') add_expr)* */
static ASTNode *parse_compare(Parser *p) {
    ASTNode *left = parse_add(p);

    while (check(p, TOKEN_EQEQ) || check(p, TOKEN_NEQ) ||
           check(p, TOKEN_LT_PIPE) || check(p, TOKEN_PIPE_GT)  ||
           check(p, TOKEN_LTE)  || check(p, TOKEN_GTE) ||
           check(p, TOKEN_IN)) {
        int   line = p->current.line;
        int   col  = p->current.col;
        char *op   = dup(p->current.value);
        advance(p);

        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = op;
        node_add_child(n, left);
        node_add_child(n, parse_add(p));
        left = n;
    }
    return left;
}

/* and_expr → not_expr ('and' not_expr)* */
static ASTNode *parse_and(Parser *p) {
    ASTNode *left = parse_not(p);

    while (check(p, TOKEN_AND)) {
        int line = p->current.line;
        int col  = p->current.col;
        advance(p);
        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = dup("and");
        node_add_child(n, left);
        node_add_child(n, parse_not(p));
        left = n;
    }
    return left;
}

/* nullish_expr → and_expr ('??' and_expr)* */
static ASTNode *parse_nullish(Parser *p) {
    ASTNode *left = parse_and(p);

    while (check(p, TOKEN_NULLISH)) {
        int line = p->current.line;
        int col  = p->current.col;
        advance(p);
        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = dup("??");
        node_add_child(n, left);
        node_add_child(n, parse_and(p));
        left = n;
    }
    return left;
}

/* or_expr → nullish_expr ('or' nullish_expr)* */
static ASTNode *parse_or(Parser *p) {
    ASTNode *left = parse_nullish(p);

    while (check(p, TOKEN_OR)) {
        int line = p->current.line;
        int col  = p->current.col;
        advance(p);
        ASTNode *n = node_new_col(NODE_BINARY_OP, line, col);
        n->str_val = dup("or");
        node_add_child(n, left);
        node_add_child(n, parse_nullish(p));
        left = n;
    }
    return left;
}

/* Top-level expression entry point. */
static ASTNode *parse_expr(Parser *p) {
    parse_depth_enter(p, p->current.line);
    ASTNode *n = parse_or(p);
    parse_depth_leave(p);
    return n;
}

/* Public version for f-string expression parsing */
ASTNode *parse_expr_public(Parser *p) {
    parser_begin(p);
    ASTNode *n = parse_expr(p);
    parser_commit(p);
    return n;
}

/* ─── Statements ────────────────────────────────────────────────────────────── */

/* func name(param: type, ...) (-> type)? : [ ... ] */
static ASTNode *parse_func(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p); /* consume 'func' */

    Token name = expect(p, TOKEN_IDENTIFIER);
    Token lp   = expect(p, TOKEN_LPAREN);
    ptoken_free(p, &lp);

    /* Parse parameter list */
    char **pnames = NULL, **ptypes = NULL;
    ASTNode **pdefaults = NULL;
    int    pcount = 0;
    int    seen_default = 0;

    while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
        Token pname = expect(p, TOKEN_IDENTIFIER);
        char *type_str = NULL;

        for (int pi = 0; pi < pcount; pi++) {
            if (strcmp(pnames[pi], pname.value) == 0)
                error_parser(pname.line, pname.col,
                             "duplicate parameter '%s'", pname.value);
        }

        /* Optional parameter type: name (: type)? */
        if (check(p, TOKEN_COLON)) {
            Token colon = expect(p, TOKEN_COLON);
            ptoken_free(p, &colon);

            if (check(p, TOKEN_COMMA) || check(p, TOKEN_RPAREN) || check(p, TOKEN_EOF)) {
                error_parser(p->current.line, p->current.col,
                             "expected parameter type after ':'");
            }

            /* Accept identifiers and keyword-type tokens (e.g. func/int/str/...) */
            type_str = dup(p->current.value);
            advance(p); /* consume type token */
        } else {
            type_str = dup("any");
        }

        /* Optional default value: name(: type)? = expr */
        ASTNode *def_expr = NULL;
        if (check(p, TOKEN_EQ)) {
            Token eq = expect(p, TOKEN_EQ);
            ptoken_free(p, &eq);
            if (check(p, TOKEN_COMMA) || check(p, TOKEN_RPAREN) || check(p, TOKEN_EOF)) {
                error_parser(p->current.line, p->current.col,
                             "expected default value after '='");
            }
            def_expr = parse_expr(p);
            seen_default = 1;
        } else if (seen_default) {
            error_parser(pname.line, pname.col,
                         "parameter without default follows parameter with default");
        }

        pnames = (char **)p_realloc(pnames, (pcount + 1) * sizeof(char *));
        ptypes = (char **)p_realloc(ptypes, (pcount + 1) * sizeof(char *));
        pdefaults = (ASTNode **)p_realloc(pdefaults, (pcount + 1) * sizeof(ASTNode *));
        pnames[pcount] = dup(pname.value);
        ptypes[pcount] = type_str;
        pdefaults[pcount] = def_expr;
        pcount++;
        ptoken_free(p, &pname);

        if (check(p, TOKEN_COMMA)) advance(p);
        else break;
    }

    Token rp    = expect(p, TOKEN_RPAREN);
    ptoken_free(p, &rp);

    /* Optional return type: -> type */
    char *ret_type = dup("void");
    if (check(p, TOKEN_ARROW)) {
        Token arrow = expect(p, TOKEN_ARROW);
        ptoken_free(p, &arrow);
        p_free(ret_type);
        ret_type = dup(p->current.value);
        advance(p); /* consume return-type token */
    }

    Token colon = expect(p, TOKEN_COLON);
    ptoken_free(p, &colon);

    ASTNode *block = parse_block(p);

    ASTNode *fn    = node_new_col(NODE_FUNC, line, col);
    fn->str_val    = dup(name.value);
    fn->param_names = pnames;
    fn->param_types = ptypes;
    fn->param_defaults = pdefaults;
    fn->param_count = pcount;
    fn->return_type = ret_type;
    ptoken_free(p, &name);
    node_add_child(fn, block);
    return fn;
}

static int is_name_token(BloomTokenType t) {
    return t == TOKEN_IDENTIFIER || t == TOKEN_INT_TYPE || t == TOKEN_FLOAT_TYPE
        || t == TOKEN_STR_TYPE || t == TOKEN_BOOL_TYPE || t == TOKEN_VOID_TYPE;
}

/* resonate "path.bx" (as name)?
 * resonate name1, name2 from "path.bx"
 * resonate name (short form, e.g. resonate str) */
static ASTNode *parse_import(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p);  /* consume 'resonate' */

    /* selective or short-name form: resonate a, b from "path.bx" / resonate str */
    if (is_name_token(p->current.type)) {
        /* Try selective import first: resonate a, b, ... from "path.bx" */
        if (peek_is(p, TOKEN_COMMA) || (peek_is(p, TOKEN_IDENTIFIER) && strcmp(p->lookahead.value, "from") == 0)) {
            ASTNode *n = node_new_col(NODE_SELECTIVE_IMPORT, line, col);
            while (1) {
                if (!is_name_token(p->current.type)) break;
                const char *nv = dup(p->current.value);
                int nl = p->current.line;
                int nc = p->current.col;
                advance(p);
                ASTNode *id = node_new_col(NODE_IDENTIFIER, nl, nc);
                id->str_val = (char*)nv;
                node_add_child(n, id);
                if (check(p, TOKEN_COMMA)) {
                    advance(p);
                    continue;
                }
                break;
            }
            if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "from") == 0) {
                advance(p);
                if (!check(p, TOKEN_STRING_LIT)) {
                    error_parser(line, p->current.col, "selective resonate expects a string path after 'from'");
                    return NULL;
                }
                n->str_val = dup(p->current.value);
                advance(p);
            } else {
                error_parser(line, p->current.col, "selective resonate expects 'from' after symbol list");
                return NULL;
            }
            return n;
        }

        /* Short-name form: resonate str  →  resonate "stdlib/str.bx" */
        {
            const char *modname = dup(p->current.value);
            advance(p);
            ASTNode *n = node_new_col(NODE_IMPORT, line, col);
            char path[256];
            snprintf(path, sizeof(path), "stdlib/%s.bx", modname);
            n->str_val = dup(path);
            p_free((void*)modname);
            return n;
        }
    }

    if (!check(p, TOKEN_STRING_LIT)) {
        error_parser(line, p->current.col, "import expects a string path");
        return NULL;
    }

    ASTNode *n = node_new_col(NODE_IMPORT, line, col);
    n->str_val = dup(p->current.value);
    advance(p);  /* consume the path string */

    /* Optional: as name */
    if (check(p, TOKEN_AS)) {
        advance(p);  /* consume 'as' */
        Token ns = expect(p, TOKEN_IDENTIFIER);
        n->namespace = dup(ns.value);
        ptoken_free(p, &ns);
    }

    return n;
}

/* <~ expr */
static ASTNode *parse_return(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p);
    ASTNode *n = node_new_col(NODE_RETURN, line, col);
    if (check(p, TOKEN_NEWLINE) || check(p, TOKEN_RBRACKET)) {
        node_add_child(n, node_new_col(NODE_NONE_LIT, line, col));
    } else {
        node_add_child(n, parse_expr(p));
    }
    return n;
}

/* </> */
static ASTNode *parse_exit(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p);
    return node_new_col(NODE_EXIT, line, col);
}

/*
 * if_stmt →
 *   'if' expr ':' block
 *   ('elif' expr ':' block)*
 *   ('else' ':' block)?
 *
 * Children layout: [cond, block, cond, block, ..., (optional else block)]
 * The else block has no preceding condition child.
 */
static ASTNode *parse_if(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p); /* consume 'if' */

    ASTNode *ifn = node_new_col(NODE_IF, line, col);

    /* Primary condition + block */
    node_add_child(ifn, parse_expr(p));
    Token colon = expect(p, TOKEN_COLON);
    ptoken_free(p, &colon);
    node_add_child(ifn, parse_block(p));

    /* Optional elif / else branches */
    skip_newlines(p);

    while (check(p, TOKEN_ELIF)) {
        advance(p);
        node_add_child(ifn, parse_expr(p));
        Token c2 = expect(p, TOKEN_COLON);
        ptoken_free(p, &c2);
        node_add_child(ifn, parse_block(p));
        skip_newlines(p);
    }

    if (check(p, TOKEN_ELSE)) {
        advance(p);
        Token c3 = expect(p, TOKEN_COLON);
        ptoken_free(p, &c3);
        node_add_child(ifn, parse_block(p));
    }

    return ifn;
}

/*
 * switch_stmt →
 *   'switch' expr ':' '[' case_clause+ else_clause? ']'
 *   case_clause  → 'case' expr ':' block
 *   else_clause  → 'else' ':' block
 *
 * Children layout: [subject, case_expr, block, ..., else_block?]
 * Empty switch and else-only switch are parser errors.
 */
static ASTNode *parse_switch(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p); /* consume 'switch' */

    ASTNode *n = node_new_col(NODE_SWITCH, line, col);
    node_add_child(n, parse_expr(p));

    Token colon = expect(p, TOKEN_COLON);
    ptoken_free(p, &colon);

    skip_newlines(p);
    Token lb = expect(p, TOKEN_LBRACKET);
    ptoken_free(p, &lb);
    skip_newlines(p);

    int case_count = 0;
    while (check(p, TOKEN_CASE)) {
        advance(p); /* consume 'case' */
        node_add_child(n, parse_expr(p));
        Token c = expect(p, TOKEN_COLON);
        ptoken_free(p, &c);
        node_add_child(n, parse_block(p));
        case_count++;
        skip_newlines(p);
    }

    if (case_count == 0) {
        error_parser(p->current.line, p->current.col,
                     "switch requires at least one case");
    }

    if (check(p, TOKEN_ELSE)) {
        advance(p); /* consume 'else' */
        Token c = expect(p, TOKEN_COLON);
        ptoken_free(p, &c);
        node_add_child(n, parse_block(p));
        skip_newlines(p);
    }

    if (!check(p, TOKEN_RBRACKET)) {
        error_parser(p->current.line, p->current.col,
                     "expected ']' to close switch, got '%s'",
                     token_type_name(p->current.type));
    }
    Token rb = expect(p, TOKEN_RBRACKET);
    ptoken_free(p, &rb);
    return n;
}

/*
 * loop_stmt →
 *   'cycle' NUMBER ':' block          (cycle N times)
 *   'cycle' 'while' expr ':' block
 *   'cycle' 'each' IDENTIFIER 'in' expr ':' block
 */
static ASTNode *parse_loop(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p); /* consume 'cycle' */

    /* loop while ... */
    if (check(p, TOKEN_WHILE)) {
        advance(p);
        ASTNode *n = node_new_col(NODE_LOOP_WHILE, line, col);
        node_add_child(n, parse_expr(p));
        Token c = expect(p, TOKEN_COLON);
        ptoken_free(p, &c);
        node_add_child(n, parse_block(p));
        return n;
    }

    /* loop each var (, index)? in expr */
    if (check(p, TOKEN_EACH)) {
        advance(p);

        /* Check for @throttle hint */
        int has_throttle = 0;
        if (check(p, TOKEN_THROTTLE)) {
            advance(p);
            has_throttle = 1;
        }

        Token var_name = expect(p, TOKEN_IDENTIFIER);

        /* Optional index variable: cycle each item, i in lst */
        ASTNode *n = node_new_col(NODE_LOOP_EACH, line, col);
        n->str_val = dup(var_name.value);
        n->throttle = has_throttle;
        ptoken_free(p, &var_name);

        if (check(p, TOKEN_COMMA)) {
            advance(p); /* consume ',' */
            Token idx_name = expect(p, TOKEN_IDENTIFIER);
            n->index_var = dup(idx_name.value);
            ptoken_free(p, &idx_name);
        }

        Token in_tok = expect(p, TOKEN_IN);
        ptoken_free(p, &in_tok);

        node_add_child(n, parse_expr(p));
        Token c = expect(p, TOKEN_COLON);
        ptoken_free(p, &c);
        node_add_child(n, parse_block(p));
        return n;
    }

    /* loop N : (integer count) */
    ASTNode *n = node_new_col(NODE_LOOP_TIMES, line, col);
    node_add_child(n, parse_expr(p));
    Token c = expect(p, TOKEN_COLON);
    ptoken_free(p, &c);
    node_add_child(n, parse_block(p));
    return n;
}

/*
 * Determine whether the current token starts a statement.
 * If current = IDENTIFIER and lookahead = '=', it's an assignment.
 */
static ASTNode *parse_statement(Parser *p) {
    skip_newlines(p);
    int line = p->current.line;

    switch (p->current.type) {
        case TOKEN_FUNC:       return parse_func(p);
        case TOKEN_ARROW_EMIT: return parse_return(p);
        case TOKEN_EXIT:       return parse_exit(p);
        case TOKEN_IF:     return parse_if(p);
        case TOKEN_SWITCH: return parse_switch(p);
        case TOKEN_CYCLE:  return parse_loop(p);
        case TOKEN_LETX: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);
            Token name = expect(p, TOKEN_IDENTIFIER);
            Token colon = expect(p, TOKEN_COLON);
            ptoken_free(p, &colon);
            ASTNode *n = node_new_col(NODE_LETX, ln, lc);
            n->str_val = dup(name.value);
            ptoken_free(p, &name);
            node_add_child(n, parse_expr(p));
            return n;
        }
        case TOKEN_RESONATE: return parse_import(p);
        case TOKEN_BREAK: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);
            return node_new_col(NODE_BREAK, ln, lc);
        }
        case TOKEN_CONTINUE: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);
            return node_new_col(NODE_CONTINUE, ln, lc);
        }
        case TOKEN_PROBE: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);
            if (check(p, TOKEN_STAR)) {
                advance(p);
                return node_new_col(NODE_PROBE_SCOPE, ln, lc);
            }
            Token var = expect(p, TOKEN_IDENTIFIER);
            ASTNode *n = node_new_col(NODE_PROBE, ln, lc);
            n->str_val = dup(var.value);
            ptoken_free(p, &var);
            while (check(p, TOKEN_COMMA)) {
                advance(p);
                Token extra = expect(p, TOKEN_IDENTIFIER);
                ASTNode *child = node_new_col(NODE_PROBE, extra.line, extra.col);
                child->str_val = dup(extra.value);
                ptoken_free(p, &extra);
                node_add_child(n, child);
            }
            return n;
        }
        case TOKEN_PULSE: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);  /* consume 'pulse' */
            Token c = expect(p, TOKEN_COLON);
            ptoken_free(p, &c);
            ASTNode *n = node_new_col(NODE_PULSE, ln, lc);
            node_add_child(n, parse_block(p));  /* child[0] = block */
            return n;
        }
        case TOKEN_TRY: {
            int ln = p->current.line;
            int lc = p->current.col;
            advance(p);  /* consume 'try' */
            Token c = expect(p, TOKEN_COLON);
            ptoken_free(p, &c);
            ASTNode *n = node_new_col(NODE_TRY_CATCH, ln, lc);
            node_add_child(n, parse_block(p));  /* child[0] = try block */
            /* catch clause: catch e: [ ... ] */
            Token catch_kw = expect(p, TOKEN_CATCH);
            ptoken_free(p, &catch_kw);
            Token err_var = expect(p, TOKEN_IDENTIFIER);
            n->str_val = dup(err_var.value);  /* store error variable name */
            ptoken_free(p, &err_var);
            Token c2 = expect(p, TOKEN_COLON);
            ptoken_free(p, &c2);
            node_add_child(n, parse_block(p));  /* child[1] = catch block */
            return n;
        }

        case TOKEN_IDENTIFIER:
            /* Assignment: name = expr (only '=', not '==') */
            if (peek_is(p, TOKEN_EQ)) {
                char *name = dup(p->current.value);
                int acol = p->current.col;
                advance(p); /* consume identifier */
                advance(p); /* consume '=' */

                ASTNode *n = node_new_col(NODE_ASSIGN, line, acol);
                n->str_val = name;
                node_add_child(n, parse_expr(p));
                return n;
            }
            /* Fall through: could be index-assign (arr[idx] = val) or expr */
            /* FALLTHROUGH */
        default: {
            /* Parse as expression; if the result is an index followed by '=',
               convert it to an index-assignment node. */
            ASTNode *expr = parse_expr(p);
            if (expr && expr->type == NODE_IDENTIFIER && check(p, TOKEN_EQ)) {
                error_parser(expr->line, p->current.col,
                    "cannot assign to '%s' using '.'; use map indexing, e.g. m[\"key\"] = value",
                    expr->str_val);
            }
            if (expr && expr->type == NODE_INDEX && check(p, TOKEN_EQ)) {
                advance(p); /* consume '=' */
                /* Convert the INDEX node in place into an index-assignment:
                   children are [obj, idx, value]. */
                expr->type = NODE_INDEX_ASSIGN;
                node_add_child(expr, parse_expr(p));
                return expr;
            }
            return expr;
        }
    }
}

/* ─── Root parser ───────────────────────────────────────────────────────────── */

ASTNode *parser_parse(Parser *p) {
    parser_begin(p);
    ASTNode *program = node_new_col(NODE_PROGRAM, 1, 1);
    skip_newlines(p);

    while (!check(p, TOKEN_EOF)) {
        ASTNode *stmt = parse_statement(p);
        if (stmt) node_add_child(program, stmt);
        skip_newlines(p);
    }

    parser_commit(p);
    return program;
}
