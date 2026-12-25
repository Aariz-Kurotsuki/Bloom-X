#ifndef PARSER_H
#define PARSER_H

#include "lexer.h"

/* ─── AST Node Types ────────────────────────────────────────────────────────── */
typedef enum {
    NODE_PROGRAM,
    NODE_BLOCK,

    NODE_LET,           /* reserved (v1 let) / internal use     */
    NODE_ASSIGN,        /* name = expr                          */

    NODE_FUNC,          /* func name(params) -> type : [block]; params may
                           carry trailing '= default' expressions        */
    NODE_RETURN,        /* <~ expr                              */
    NODE_EXIT,          /* </>                                  */

    NODE_IF,            /* if/elif/else chain                   */
    NODE_SWITCH,        /* switch/case multi-way branch         */
    NODE_LOOP_TIMES,    /* loop N :                             */
    NODE_LOOP_WHILE,    /* loop while cond :                    */
    NODE_LOOP_EACH,     /* loop each var in expr :              */

    NODE_BINARY_OP,     /* left OP right                        */
    NODE_UNARY_OP,      /* OP operand                           */

    NODE_CALL,          /* callee(arg, ...)                     */
    NODE_IDENTIFIER,    /* bare name                            */
    NODE_INDEX,         /* obj[idx]  (read)                     */
    NODE_INDEX_ASSIGN,  /* obj[idx] = val  (write, Stage 3)    */

    NODE_INT_LIT,
    NODE_FLOAT_LIT,
    NODE_STRING_LIT,
    NODE_FSTRING,
    NODE_BOOL_LIT,
    NODE_NONE_LIT,
    NODE_LIST,
    NODE_MAP_LIT,
    NODE_IMPORT,    /* resonate "path.bx" (Stage 6)            */
    NODE_SELECTIVE_IMPORT, /* resonate a, b from "path.bx"      */
    NODE_BREAK,     /* break                                    */
    NODE_CONTINUE,  /* continue                                 */
    NODE_PROBE,     /* probe x                                  */
    NODE_PROBE_SCOPE, /* probe *                                */
    NODE_PULSE,     /* pulse: [ ... <~ value ]                  */
    NODE_TRY_CATCH, /* try: [ ... ] catch e: [ ... ] */
    NODE_LETX,      /* letx x: value */
    NODE_PUSH_INTO, /* (expr) :> target */
    NODE_FOREIGN,   /* foreign "lib.so": [ func/struct/callback declarations ] */
    NODE_STRUCT,    /* foreign struct decl: str_val=name, fields in param_names/types/param_count */
    NODE_CALLBACK   /* foreign callback decl: str_val=name, args in param_types, return_type */
} NodeType;

/* ─── AST Node ──────────────────────────────────────────────────────────────── */
typedef struct ASTNode {
    NodeType type;

    /* Scalar payload — meaning depends on node type (see comments below). */
    char      *str_val;     /* identifier name, operator symbol, string value */
    long long  int_val;     /* integer literal                                */
    double     float_val;   /* float literal                                  */
    int        bool_val;    /* 1 = true, 0 = false                            */
    char      *namespace;   /* for namespaced imports (resonate ... as name)  */
    char      *index_var;   /* optional index var for NODE_LOOP_EACH          */
    int        throttle;    /* 1 if @throttle hint present on loop            */
    int        grouped;     /* 1 if the expression was written in parentheses */

    /* Children array — meaning is node-type-specific (documented in parser.c). */
    struct ASTNode **children;
    int              child_count;
    int              child_cap;   /* allocated capacity of `children` (parser-internal) */

    /* Function-specific (used only for NODE_FUNC). */
    char **param_names;     /* array of parameter name strings  */
    char **param_types;     /* array of parameter type strings  */
    struct ASTNode **param_defaults; /* per-param default expr, or NULL if required */
    int    param_count;
    char  *return_type;     /* return type string               */

    int line;
    int col;    /* 1-based source column of the construct's first token */
} ASTNode;

/* ─── Parser State ──────────────────────────────────────────────────────────── */
#define BX_MAX_PARSE_DEPTH 256

typedef struct {
    Lexer *lexer;
    Token  current;   /* most recently consumed token */
    Token  lookahead; /* next token (one-token look-ahead) */
    int    had_error;
    int    depth;     /* recursive descent nesting guard */
    int    primed;    /* initial two tokens have been fetched */
    void **allocs;    /* allocations owned by an in-progress parse */
    int    alloc_count;
    int    alloc_cap;
    void **alloc_ht;  /* pointer -> index in allocs (open-addressed hash set) */
    int    alloc_ht_cap;
    int    alloc_ht_used;
    int    alloc_ht_tombs;
} Parser;

/* ─── Public API ────────────────────────────────────────────────────────────── */
Parser  *parser_new(Lexer *l);
ASTNode *parser_parse(Parser *p);   /* returns the root NODE_PROGRAM node */
ASTNode *parse_expr_public(Parser *p);  /* public expression parser for f-strings */
void     parser_free(Parser *p);
void     ast_free(ASTNode *node);
/* Deep copy (JIT loop-body batch, item 9b: pure-function inlining keeps a
   copy of each `func` definition with its chunk so the native loop can
   inline the body at run time).  Free with ast_free(). */
ASTNode *ast_clone(const ASTNode *node);

/* Pretty-print the AST (for debugging). */
void ast_print(const ASTNode *node, int depth);

#endif /* PARSER_H */
