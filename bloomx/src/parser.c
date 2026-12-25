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
#include <stdint.h>
#include <errno.h>
#include <limits.h>

/* ─── Memory helpers ────────────────────────────────────────────────────────── */

/* Every allocation made while a parse is in progress is registered here.
   A successful parse commits ownership to the returned AST / caller; an error
   longjmp leaves the partial parse to parser_free(), which releases all
   registered blocks exactly once. */
static BX_TLS Parser *g_active_parser = NULL;   /* per thread: bx_tls.h */

/* Pointer -> index lookup for the in-progress allocation list.  A linear
   scan here made parsing quadratic (every token free and every realloc
   walked the whole list), so lookups go through an open-addressed hash set
   with tombstones.  Table slots hold index + 2 (0 = empty, 1 = tombstone);
   the table itself is a bx_ block that p_free()/parser_free() release. */
#define PARSE_HT_TOMB ((void *)(uintptr_t)1)

static size_t ptr_hash(const void *ptr) {
    uint64_t x = (uint64_t)(uintptr_t)ptr;
    x >>= 4;
    x *= 0x9E3779B97F4A7C15ULL;
    return (size_t)(x ^ (x >> 32));
}

static void parse_ht_rehash(Parser *p, int new_cap) {
    /* bx_calloc aborts (via the standard OOM path) rather than returning
       NULL, so a failed rehash can never leave a tracked allocation missing
       from the table. */
    void **nt = (void **)bx_calloc((size_t)new_cap, sizeof(void *));
    size_t mask = (size_t)new_cap - 1;
    for (int i = 0; i < p->alloc_count; i++) {
        size_t h = ptr_hash(p->allocs[i]) & mask;
        while (nt[h]) h = (h + 1) & mask;
        nt[h] = (void *)(uintptr_t)(i + 2);
    }
    bx_free(p->alloc_ht);
    p->alloc_ht = nt;
    p->alloc_ht_cap = new_cap;
    p->alloc_ht_used = p->alloc_count;
    p->alloc_ht_tombs = 0;
}

/* Insert allocs[idx] into the (already sized) hash table. */
static void parse_ht_insert(Parser *p, int idx) {
    size_t mask = (size_t)p->alloc_ht_cap - 1;
    size_t h = ptr_hash(p->allocs[idx]) & mask;
    while (p->alloc_ht[h] && p->alloc_ht[h] != PARSE_HT_TOMB)
        h = (h + 1) & mask;
    if (p->alloc_ht[h] == PARSE_HT_TOMB) p->alloc_ht_tombs--;
    p->alloc_ht_used++;
    p->alloc_ht[h] = (void *)(uintptr_t)(idx + 2);
}

/* Find the allocs index for `ptr`, or -1 when it is not tracked. */
static int parse_ht_find(Parser *p, const void *ptr) {
    if (!p->alloc_ht || p->alloc_ht_cap == 0) return -1;
    size_t mask = (size_t)p->alloc_ht_cap - 1;
    size_t h = ptr_hash(ptr) & mask;
    for (;;) {
        void *e = p->alloc_ht[h];
        if (!e) return -1;
        if (e != PARSE_HT_TOMB) {
            int idx = (int)(uintptr_t)e - 2;
            if (idx >= 0 && idx < p->alloc_count && p->allocs[idx] == ptr)
                return idx;
        }
        h = (h + 1) & mask;
    }
}

/* Remove the table entry that points at allocs[idx] whose pointer is `ptr`. */
static void parse_ht_remove(Parser *p, const void *ptr, int idx) {
    if (!p->alloc_ht || p->alloc_ht_cap == 0) return;
    size_t mask = (size_t)p->alloc_ht_cap - 1;
    size_t h = ptr_hash(ptr) & mask;
    for (;;) {
        void *e = p->alloc_ht[h];
        if (!e) return;
        if (e != PARSE_HT_TOMB && (int)(uintptr_t)e - 2 == idx) {
            p->alloc_ht[h] = PARSE_HT_TOMB;
            p->alloc_ht_used--;
            p->alloc_ht_tombs++;
            return;
        }
        h = (h + 1) & mask;
    }
}

static void parse_track(Parser *p, void *ptr) {
    if (!p || !ptr) return;
    if (p->alloc_count >= p->alloc_cap) {
        int new_cap = p->alloc_cap ? p->alloc_cap * 2 : 64;
        void **na = (void **)bx_realloc(p->allocs, (size_t)new_cap * sizeof(void *));
        p->allocs = na;
        p->alloc_cap = new_cap;
    }
    int idx = p->alloc_count++;
    p->allocs[idx] = ptr;
    /* Count tombstones as occupied too: if live + tombstone slots ever filled
       the table, probing for an absent pointer would loop forever. */
    if (p->alloc_ht_cap == 0 ||
        (p->alloc_ht_used + p->alloc_ht_tombs + 1) * 4 >= p->alloc_ht_cap * 3) {
        int nc = p->alloc_ht_cap ? p->alloc_ht_cap : 128;
        if ((p->alloc_ht_used + p->alloc_ht_tombs + 1) * 4 >= nc * 3) nc *= 2;
        parse_ht_rehash(p, nc);
    } else {
        parse_ht_insert(p, idx);
    }
}

static void parse_untrack(Parser *p, void *ptr) {
    if (!p || !ptr) return;
    int idx = parse_ht_find(p, ptr);
    if (idx < 0) return;
    parse_ht_remove(p, ptr, idx);
    int last = p->alloc_count - 1;
    if (idx != last) {
        p->allocs[idx] = p->allocs[last];
        parse_ht_remove(p, p->allocs[idx], last);
        parse_ht_insert(p, idx);
    }
    p->alloc_count--;
    /* Re-insertion after a swap can land on an empty slot; keep the table
       from creeping up to full of tombstones. */
    if (p->alloc_ht_cap > 0 &&
        (p->alloc_ht_used + p->alloc_ht_tombs + 1) * 4 >= p->alloc_ht_cap * 3)
        parse_ht_rehash(p, p->alloc_ht_cap);
}

static void parse_ht_free(Parser *p) {
    bx_free(p->alloc_ht);
    p->alloc_ht = NULL;
    p->alloc_ht_cap = 0;
    p->alloc_ht_used = 0;
    p->alloc_ht_tombs = 0;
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
    Parser *p = g_active_parser;
    if (!p) return bx_realloc(old, n);
    int idx = old ? parse_ht_find(p, old) : -1;
    void *r = bx_realloc(old, n);
    if (idx >= 0) {
        if (r != old) {
            parse_ht_remove(p, old, idx);
            p->allocs[idx] = r;
            parse_ht_insert(p, idx);
        }
    } else if (r) {
        parse_track(p, r);
    }
    return r;
}

static void p_free(void *ptr) {
    if (!ptr) return;
    parse_untrack(g_active_parser, ptr);
    bx_free(ptr);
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

/* Parameter list being parsed (function / lambda signature).  Arrays grow
   geometrically and a small hash set detects duplicate names in O(1), so
   signatures with many parameters parse linearly (both the per-param realloc
   and the duplicate scan used to be quadratic).  All blocks are parser-owned
   (p_*), so an error longjmp still releases them in parser_free(); on success
   the three arrays transfer to the NODE_FUNC and only the hash is freed. */
typedef struct {
    char    **names;
    char    **types;
    ASTNode **defaults;
    int       count;
    int       cap;
    int      *ht;      /* (param index + 1), 0 = empty */
    int       ht_cap;  /* power of two */
} ParamList;

static uint32_t param_name_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

static void param_ht_insert(ParamList *pl, int idx) {
    int mask = pl->ht_cap - 1;
    int i = (int)(param_name_hash(pl->names[idx]) & (uint32_t)mask);
    while (pl->ht[i]) i = (i + 1) & mask;
    pl->ht[i] = idx + 1;
}

static void param_ht_grow(ParamList *pl) {
    int nc = pl->ht_cap ? pl->ht_cap * 2 : 16;
    int *old = pl->ht;
    pl->ht = (int *)p_calloc((size_t)nc, sizeof(int));
    pl->ht_cap = nc;
    for (int i = 0; i < pl->count; i++) param_ht_insert(pl, i);
    p_free(old);
}

static int param_find(ParamList *pl, const char *name) {
    if (!pl->ht || pl->ht_cap == 0) return -1;
    int mask = pl->ht_cap - 1;
    int i = (int)(param_name_hash(name) & (uint32_t)mask);
    while (pl->ht[i]) {
        int idx = pl->ht[i] - 1;
        if (strcmp(pl->names[idx], name) == 0) return idx;
        i = (i + 1) & mask;
    }
    return -1;
}

static void param_add(ParamList *pl, const char *name, char *type,
                      ASTNode *def) {
    if (pl->ht_cap == 0 || (pl->count + 1) * 10 >= pl->ht_cap * 7)
        param_ht_grow(pl);
    if (pl->count >= pl->cap) {
        int nc = pl->cap ? pl->cap * 2 : 4;
        pl->names    = (char **)p_realloc(pl->names, (size_t)nc * sizeof(char *));
        pl->types    = (char **)p_realloc(pl->types, (size_t)nc * sizeof(char *));
        pl->defaults = (ASTNode **)p_realloc(pl->defaults, (size_t)nc * sizeof(ASTNode *));
        pl->cap = nc;
    }
    int idx = pl->count++;
    pl->names[idx]    = dup(name);
    pl->types[idx]    = type;
    pl->defaults[idx] = def;
    param_ht_insert(pl, idx);
}

static void param_list_free_ht(ParamList *pl) {
    p_free(pl->ht);
    pl->ht = NULL;
    pl->ht_cap = 0;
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

/* Append with geometric growth: reallocating on every child made building
   large blocks/program lists quadratic. */
static void node_add_child(ASTNode *parent, ASTNode *child) {
    if (parent->child_count >= parent->child_cap) {
        int new_cap = parent->child_cap ? parent->child_cap * 2 : 4;
        parent->children = (ASTNode **)p_realloc(
            parent->children, (size_t)new_cap * sizeof(ASTNode *));
        parent->child_cap = new_cap;
    }
    parent->children[parent->child_count++] = child;
}

/* ─── AST destructor ────────────────────────────────────────────────────────── */

/* Every ASTNode and every string/array it owns is a bx_ block (both the
   parser's p_* allocators and ast_clone/bxcache use the bx_ family), so the
   destructor releases all of them with bx_free().  While an embedded instance
   is entered this also uncharges the node from its memory budget. */
void ast_free(ASTNode *n) {
    if (!n) return;
    bx_free(n->str_val);
    bx_free(n->namespace);
    bx_free(n->index_var);
    bx_free(n->return_type);
    for (int i = 0; i < n->param_count; i++) {
        bx_free(n->param_names[i]);
        bx_free(n->param_types[i]);
        if (n->param_defaults) ast_free(n->param_defaults[i]);
    }
    bx_free(n->param_names);
    bx_free(n->param_types);
    bx_free(n->param_defaults);
    for (int i = 0; i < n->child_count; i++)
        ast_free(n->children[i]);
    bx_free(n->children);
    bx_free(n);
}

/* ─── AST deep clone (JIT loop-body batch, item 9b) ──────────────────────────
   Owned by the bytecode chunk of the `func` definition (Chunk.func_ast) and
   released with ast_free() when that chunk is destroyed.  A failed clone
   returns NULL (the compiler reports out of memory); partial nodes are
   released by ast_free() above. */
static char *ast_clone_str(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *d = (char *)bx_malloc(len);
    if (d) memcpy(d, s, len);
    return d;
}

ASTNode *ast_clone(const ASTNode *n) {
    if (!n) return NULL;
    ASTNode *c = (ASTNode *)bx_calloc(1, sizeof(ASTNode));
    if (!c) return NULL;
    c->type        = n->type;
    c->str_val     = ast_clone_str(n->str_val);
    c->int_val     = n->int_val;
    c->float_val   = n->float_val;
    c->bool_val    = n->bool_val;
    c->namespace   = ast_clone_str(n->namespace);
    c->index_var   = ast_clone_str(n->index_var);
    c->throttle    = n->throttle;
    c->grouped     = n->grouped;
    c->return_type = ast_clone_str(n->return_type);
    c->line        = n->line;
    c->col         = n->col;
    if (n->param_count > 0) {
        int pc = n->param_count;
        c->param_names = (char **)bx_calloc((size_t)pc, sizeof(char *));
        c->param_types = (char **)bx_calloc((size_t)pc, sizeof(char *));
        if (n->param_defaults)
            c->param_defaults = (ASTNode **)bx_calloc((size_t)pc, sizeof(ASTNode *));
        if (!c->param_names || !c->param_types ||
            (n->param_defaults && !c->param_defaults)) {
            ast_free(c);
            return NULL;
        }
        c->param_count = pc;
        for (int i = 0; i < pc; i++) {
            c->param_names[i] = ast_clone_str(n->param_names ? n->param_names[i] : NULL);
            c->param_types[i] = ast_clone_str(n->param_types ? n->param_types[i] : NULL);
            if (n->param_defaults && n->param_defaults[i]) {
                c->param_defaults[i] = ast_clone(n->param_defaults[i]);
                if (!c->param_defaults[i]) { ast_free(c); return NULL; }
            }
        }
    }
    if (n->child_count > 0) {
        int cc = n->child_count;
        c->children = (ASTNode **)bx_calloc((size_t)cc, sizeof(ASTNode *));
        if (!c->children) { ast_free(c); return NULL; }
        c->child_count = cc;
        c->child_cap = cc;
        for (int i = 0; i < cc; i++) {
            c->children[i] = ast_clone(n->children[i]);
            if (!c->children[i]) { ast_free(c); return NULL; }
        }
    }
    return c;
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
        case NODE_FOREIGN:    return "FOREIGN";
        case NODE_STRUCT:     return "STRUCT";
        case NODE_CALLBACK:   return "CALLBACK";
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
        case NODE_FOREIGN:     printf(" \"%s\"", n->str_val ? n->str_val : ""); break;
        case NODE_STRUCT:
        case NODE_CALLBACK:    printf(" %s", n->str_val ? n->str_val : ""); break;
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
            bx_free(p->allocs[i]);
        p->alloc_count = 0;
    }
    bx_free(p->allocs);
    p->allocs = NULL;
    parse_ht_free(p);
    if (g_active_parser == p) g_active_parser = NULL;
    token_free(&p->current);
    token_free(&p->lookahead);
    bx_free(p);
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
    bx_free(p->allocs);
    p->allocs = NULL;
    p->alloc_count = 0;
    p->alloc_cap = 0;
    parse_ht_free(p);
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

    /* Integer literal.  Out-of-range literals are a compile error: the int
       type is 64-bit signed, and arithmetic overflow raises at run time, so
       a literal that cannot be represented is rejected rather than clamped.
       LLONG_MIN is reachable as the unary-minus form (-9223372036854775808),
       handled in parse_unary. */
    if (check(p, TOKEN_NUMBER_INT)) {
        errno = 0;
        char *endp = NULL;
        unsigned long long uv = strtoull(p->current.value, &endp, 10);
        if (errno == ERANGE || uv > (unsigned long long)LLONG_MAX) {
            error_parser(line, col,
                "integer literal out of range for a 64-bit int (max 9223372036854775807); "
                "write it as a float literal (e.g. %s.0) for a larger value",
                p->current.value);
        }
        ASTNode *n  = node_new_col(NODE_INT_LIT, line, col);
        n->int_val  = (long long)uv;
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
                list_node->child_cap = 0;
                p_free(list_node->children);
                list_node->children = NULL;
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
        /* Mark the node as explicitly parenthesized: unparenthesized chained
           comparisons are a compile error, `(a <| b) == c` is not. */
        if (first) first->grouped = 1;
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

        ParamList pl = { 0 };
        int    seen_default = 0;

        while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
            Token pname = expect(p, TOKEN_IDENTIFIER);
            char *type_str = NULL;

            if (param_find(&pl, pname.value) >= 0)
                error_parser(pname.line, pname.col,
                             "duplicate parameter '%s'", pname.value);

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

            param_add(&pl, pname.value, type_str, def_expr);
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
        fn->param_names = pl.names;
        fn->param_types = pl.types;
        fn->param_defaults = pl.defaults;
        fn->param_count = pl.count;
        fn->return_type = ret_type;
        param_list_free_ht(&pl);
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

    if (check(p, TOKEN_AMP)) {
        int col = p->current.col;
        advance(p);
        if (!check(p, TOKEN_IDENTIFIER))
            error_parser(p->current.line, p->current.col,
                         "'&' expects a variable name");
        Token var = expect(p, TOKEN_IDENTIFIER);
        ASTNode *ref = node_new_col(NODE_UNARY_OP, line, col);
        ref->str_val = dup("&");
        ASTNode *id = node_new_col(NODE_IDENTIFIER, var.line, var.col);
        id->str_val = dup(var.value);
        node_add_child(ref, id);
        ptoken_free(p, &var);
        parse_depth_leave(p);
        return ref;
    }

    if (check(p, TOKEN_MINUS)) {
        int col = p->current.col;
        advance(p);
        /* -9223372036854775808 (LLONG_MIN): the magnitude is one past
           LLONG_MAX, so it is accepted only directly under this unary minus. */
        if (check(p, TOKEN_NUMBER_INT)) {
            errno = 0;
            char *endp = NULL;
            unsigned long long uv = strtoull(p->current.value, &endp, 10);
            if (errno != ERANGE && uv == (unsigned long long)LLONG_MAX + 1ULL) {
                ASTNode *lit = node_new_col(NODE_INT_LIT, line, col);
                lit->int_val = LLONG_MIN;
                advance(p);
                parse_depth_leave(p);
                return lit;
            }
        }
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
    ParamList pl = { 0 };
    int    seen_default = 0;

    while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
        Token pname = expect(p, TOKEN_IDENTIFIER);
        char *type_str = NULL;

        if (param_find(&pl, pname.value) >= 0)
            error_parser(pname.line, pname.col,
                         "duplicate parameter '%s'", pname.value);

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

        param_add(&pl, pname.value, type_str, def_expr);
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
    fn->param_names = pl.names;
    fn->param_types = pl.types;
    fn->param_defaults = pl.defaults;
    fn->param_count = pl.count;
    fn->return_type = ret_type;
    param_list_free_ht(&pl);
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

/* foreign "lib.so": [ func name(param: type, ...) -> type ... ]
 *
 * Declares C functions from a shared library at top level of a script or
 * resonated bridge module.
 * Signatures only (no bodies); types are validated by the compiler. */
static ASTNode *parse_foreign(Parser *p) {
    int line = p->current.line;
    int col  = p->current.col;
    advance(p); /* consume 'foreign' */

    if (!check(p, TOKEN_STRING_LIT)) {
        error_parser(p->current.line, p->current.col,
                     "foreign expects a library path string, got '%s'",
                     token_type_name(p->current.type));
        return NULL;
    }
    Token lib = expect(p, TOKEN_STRING_LIT);
    ASTNode *n = node_new_col(NODE_FOREIGN, line, col);
    n->str_val = dup(lib.value);
    ptoken_free(p, &lib);

    Token colon = expect(p, TOKEN_COLON);
    ptoken_free(p, &colon);
    Token lb = expect(p, TOKEN_LBRACKET);
    ptoken_free(p, &lb);
    skip_newlines(p);

    int count = 0;
    while (!check(p, TOKEN_RBRACKET) && !check(p, TOKEN_EOF)) {
        /* Gate 3b/3c: contextual declaration kinds inside the foreign block.
           `struct Name: [ field: type, ... ]` and
           `callback Name: (type, ...) -> type`.  Both words stay ordinary
           identifiers everywhere else in the language. */
        if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "struct") == 0) {
            int sline = p->current.line, scol = p->current.col;
            advance(p); /* struct */
            Token sname = expect(p, TOKEN_IDENTIFIER);
            Token sc = expect(p, TOKEN_COLON);
            ptoken_free(p, &sc);
            Token slb = expect(p, TOKEN_LBRACKET);
            ptoken_free(p, &slb);
            skip_newlines(p);
            ParamList pl = { 0 };
            while (!check(p, TOKEN_RBRACKET) && !check(p, TOKEN_EOF)) {
                Token fname = expect(p, TOKEN_IDENTIFIER);
                if (param_find(&pl, fname.value) >= 0)
                    error_parser(fname.line, fname.col,
                                 "duplicate struct field '%s'", fname.value);
                Token fc = expect(p, TOKEN_COLON);
                ptoken_free(p, &fc);
                if (!is_name_token(p->current.type)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected field type after ':', got '%s'",
                                 token_type_name(p->current.type));
                }
                char *ftype = dup(p->current.value);
                advance(p);
                param_add(&pl, fname.value, ftype, NULL);
                ptoken_free(p, &fname);
                skip_newlines(p);
                if (check(p, TOKEN_COMMA)) { advance(p); skip_newlines(p); }
            }
            Token srb = expect(p, TOKEN_RBRACKET);
            ptoken_free(p, &srb);
            ASTNode *sn = node_new_col(NODE_STRUCT, sline, scol);
            sn->str_val = dup(sname.value);
            sn->param_names = pl.names;
            sn->param_types = pl.types;
            sn->param_defaults = pl.defaults;
            sn->param_count = pl.count;
            param_list_free_ht(&pl);
            ptoken_free(p, &sname);
            node_add_child(n, sn);
            skip_newlines(p);
            if (check(p, TOKEN_COMMA)) { advance(p); skip_newlines(p); }
            continue;
        }
        if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "callback") == 0) {
            int cline = p->current.line, ccol = p->current.col;
            advance(p); /* callback */
            Token cname = expect(p, TOKEN_IDENTIFIER);
            Token cc = expect(p, TOKEN_COLON);
            ptoken_free(p, &cc);
            Token clp = expect(p, TOKEN_LPAREN);
            ptoken_free(p, &clp);
            ParamList pl = { 0 };
            int apos = 0;
            while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
                if (!is_name_token(p->current.type)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected callback parameter type, got '%s'",
                                 token_type_name(p->current.type));
                }
                char *atype = dup(p->current.value);
                advance(p);
                char aname[16];
                snprintf(aname, sizeof(aname), "arg%d", ++apos);
                param_add(&pl, aname, atype, NULL);
                if (check(p, TOKEN_COMMA)) advance(p);
                else break;
            }
            Token crp = expect(p, TOKEN_RPAREN);
            ptoken_free(p, &crp);
            if (!check(p, TOKEN_ARROW)) {
                error_parser(p->current.line, p->current.col,
                             "callback '%s' needs an explicit '-> type'", cname.value);
            }
            Token carrow = expect(p, TOKEN_ARROW);
            ptoken_free(p, &carrow);
            if (!is_name_token(p->current.type) && !check(p, TOKEN_NONE)) {
                error_parser(p->current.line, p->current.col,
                             "expected callback return type after '->', got '%s'",
                             token_type_name(p->current.type));
            }
            char *cret = dup(p->current.value);
            advance(p);
            ASTNode *cn = node_new_col(NODE_CALLBACK, cline, ccol);
            cn->str_val = dup(cname.value);
            cn->param_names = pl.names;
            cn->param_types = pl.types;
            cn->param_defaults = pl.defaults;
            cn->param_count = pl.count;
            cn->return_type = cret;
            param_list_free_ht(&pl);
            ptoken_free(p, &cname);
            node_add_child(n, cn);
            skip_newlines(p);
            if (check(p, TOKEN_COMMA)) { advance(p); skip_newlines(p); }
            continue;
        }
        if (!check(p, TOKEN_FUNC)) {
            error_parser(p->current.line, p->current.col,
                         "expected 'func', 'struct' or 'callback' inside foreign declaration, got '%s'",
                         token_type_name(p->current.type));
            return n;
        }
        int fline = p->current.line;
        int fcol  = p->current.col;
        advance(p); /* consume 'func' */

        Token name = expect(p, TOKEN_IDENTIFIER);
        Token lp   = expect(p, TOKEN_LPAREN);
        ptoken_free(p, &lp);

        ParamList pl = { 0 };
        while (!check(p, TOKEN_RPAREN) && !check(p, TOKEN_EOF)) {
            Token pname = expect(p, TOKEN_IDENTIFIER);
            if (param_find(&pl, pname.value) >= 0)
                error_parser(pname.line, pname.col,
                             "duplicate parameter '%s'", pname.value);
            if (!check(p, TOKEN_COLON))
                error_parser(p->current.line, p->current.col,
                             "foreign parameter '%s' needs a type", pname.value);
            Token c = expect(p, TOKEN_COLON);
            ptoken_free(p, &c);
            char typebuf[64];
            typebuf[0] = '\0';
            /* Gate 3a: parameter mode prefixes/suffixes.  'out' is contextual
               (only recognised right after ':'), 'consumes' only right after a
               type word; neither is a lexer keyword, so user identifiers keep
               working.  Gate 3a-2: 'in' is the lexer keyword TOKEN_IN (it is
               only accepted right here, after ':'; `in T` is a copy-in list
               or, for a declared struct, a const-pointer copy-in). */
            if (check(p, TOKEN_IN)) {
                advance(p);
                if (!is_name_token(p->current.type)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected parameter type after 'in', got '%s'",
                                 token_type_name(p->current.type));
                    bx_free(pname.value);
                    break;
                }
                snprintf(typebuf, sizeof(typebuf), "in %s", p->current.value);
                advance(p);
                if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "consumes") == 0) {
                    size_t bl = strlen(typebuf);
                    if (bl + 10 < sizeof(typebuf))
                        snprintf(typebuf + bl, sizeof(typebuf) - bl, " consumes");
                    advance(p);
                }
            } else if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "out") == 0) {
                advance(p);
                if (!is_name_token(p->current.type)) {
                    error_parser(p->current.line, p->current.col,
                                 "expected parameter type after 'out', got '%s'",
                                 token_type_name(p->current.type));
                    bx_free(pname.value);
                    break;
                }
                snprintf(typebuf, sizeof(typebuf), "out %s", p->current.value);
                advance(p);
                /* `out T consumes` parses so the compiler can reject it with
                   the specific 'consumes' message (ffi_param_parse rc 2). */
                if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "consumes") == 0) {
                    size_t bl = strlen(typebuf);
                    if (bl + 10 < sizeof(typebuf))
                        snprintf(typebuf + bl, sizeof(typebuf) - bl, " consumes");
                    advance(p);
                }
            } else {
                if (!is_name_token(p->current.type)) {
                    if (check(p, TOKEN_NONE))
                        error_parser(p->current.line, p->current.col,
                                     "foreign parameter '%s': 'none' is only valid as a return type",
                                     pname.value);
                    error_parser(p->current.line, p->current.col,
                                 "expected parameter type after ':', got '%s'",
                                 token_type_name(p->current.type));
                    bx_free(pname.value);
                    break;
                }
                snprintf(typebuf, sizeof(typebuf), "%s", p->current.value);
                advance(p); /* consume type token */
                if (check(p, TOKEN_IDENTIFIER) && strcmp(p->current.value, "consumes") == 0) {
                    size_t bl = strlen(typebuf);
                    if (bl + 10 < sizeof(typebuf))
                        snprintf(typebuf + bl, sizeof(typebuf) - bl, " consumes");
                    advance(p);
                }
            }
            char *type_str = dup(typebuf);
            param_add(&pl, pname.value, type_str, NULL);
            ptoken_free(p, &pname);
            if (check(p, TOKEN_COMMA)) advance(p);
            else break;
        }

        Token rp = expect(p, TOKEN_RPAREN);
        ptoken_free(p, &rp);

        if (!check(p, TOKEN_ARROW)) {
            error_parser(p->current.line, p->current.col,
                         "foreign function '%s' needs an explicit '-> type'",
                         name.value);
            param_list_free_ht(&pl);
            ptoken_free(p, &name);
            return n;
        }
        Token arrow = expect(p, TOKEN_ARROW);
        ptoken_free(p, &arrow);
        if (!is_name_token(p->current.type) && !check(p, TOKEN_NONE)) {
            error_parser(p->current.line, p->current.col,
                         "expected return type after '->', got '%s'",
                         token_type_name(p->current.type));
            param_list_free_ht(&pl);
            ptoken_free(p, &name);
            return n;
        }
        char *ret_type = dup(p->current.value);
        advance(p); /* consume return-type token */

        if (check(p, TOKEN_COLON)) {
            error_parser(p->current.line, p->current.col,
                         "foreign function '%s' declares no body", name.value);
            bx_free(ret_type);
            param_list_free_ht(&pl);
            ptoken_free(p, &name);
            return n;
        }

        ASTNode *fn = node_new_col(NODE_FUNC, fline, fcol);
        fn->str_val        = dup(name.value);
        fn->param_names    = pl.names;
        fn->param_types    = pl.types;
        fn->param_defaults = pl.defaults;
        fn->param_count    = pl.count;
        fn->return_type    = ret_type;
        param_list_free_ht(&pl);
        ptoken_free(p, &name);
        node_add_child(n, fn);
        count++;

        skip_newlines(p);
        if (check(p, TOKEN_COMMA)) { advance(p); skip_newlines(p); }
    }

    if (count == 0)
        error_parser(line, col, "foreign declaration needs at least one function");
    Token rb = expect(p, TOKEN_RBRACKET);
    ptoken_free(p, &rb);
    return n;
}

static ASTNode *parse_statement(Parser *p) {
    skip_newlines(p);
    int line = p->current.line;

    switch (p->current.type) {
        case TOKEN_FUNC:       return parse_func(p);
        case TOKEN_FOREIGN:    return parse_foreign(p);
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
