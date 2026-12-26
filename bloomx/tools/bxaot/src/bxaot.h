/* bxaot.h — common definitions for the bxaot Bloom-X AOT compiler.
 *
 * bxaot compiles a statically typed subset of Bloom-X directly to x86-64
 * machine code in a static Linux ELF64 executable.  No assembler, linker or
 * libc is used: the generated program talks to the kernel through syscalls.
 * See README.md for the supported subset, safety model and limits.
 */
#ifndef BXAOT_H
#define BXAOT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BXAOT_VERSION "0.1.0"
#define BXAOT_EXIT_COMPILE 1
#define BXAOT_EXIT_USAGE   2
#define BXAOT_EXIT_RUNTIME 70

/* ── Types ─────────────────────────────────────────────────────────────── */
typedef enum { TY_INT, TY_BOOL, TY_STR, TY_LIST, TY_VOID } Type;

const char *type_name(Type t);

/* ── Tokens ────────────────────────────────────────────────────────────── */
typedef enum {
    TK_EOF = 0, TK_NL, TK_INT, TK_STR, TK_IDENT,
    TK_LETX, TK_FUNC, TK_IF, TK_ELIF, TK_ELSE,
    TK_CYCLE, TK_WHILE, TK_EACH, TK_IN,
    TK_BREAK, TK_CONTINUE, TK_TRUE, TK_FALSE, TK_AND, TK_OR, TK_NOT,
    TK_RETURN,                              /* <~ */
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_EQEQ, TK_NEQ, TK_LT, TK_GT, TK_LE, TK_GE,   /* <| |> <= >= == != */
    TK_ASSIGN, TK_COLON, TK_COMMA, TK_DOTDOT,
    TK_LPAREN, TK_RPAREN, TK_LBRACKET, TK_RBRACKET,
    TK_SLASH_BRACKET,                       /* /[ */
    TK_ARROW                                /* -> */
} TokKind;

typedef struct {
    TokKind kind;
    int line;
    int64_t ival;       /* TK_INT: 0..9223372036854775808 (magnitude for -) */
    int int_min_mag;    /* TK_INT: literal was 9223372036854775808 */
    char *sval;         /* TK_STR/TK_IDENT: owned, NUL-terminated */
    size_t slen;        /* TK_STR: byte length */
} Token;

typedef struct {
    Token *toks;
    int n;
    const char *file;
} TokenList;

/* ── AST ───────────────────────────────────────────────────────────────── */
typedef enum {
    EX_INT, EX_STR, EX_BOOL, EX_VAR, EX_LIST, EX_INDEX,
    EX_UNARY, EX_BINARY, EX_CALL
} ExprKind;

typedef enum {
    BI_NONE = 0, BI_WRITE, BI_STR_LEN, BI_STR_BYTES, BI_STR_CHAR,
    BI_LIST_LEN, BI_LIST_PUSH, BI_LIST_POP
} Builtin;

typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct Func Func;

struct Expr {
    ExprKind kind;
    int line;
    Type ty;            /* filled by type checker */
    union {
        int64_t ival;
        struct { char *data; size_t len; int dlabel; } str;
        int bval;
        struct { char *name; int slot; Type vty; } var;
        struct { Expr **items; int n; } list;
        struct { Expr *obj; Expr *idx; } index;
        struct { TokKind op; Expr *a; } unary;
        struct { TokKind op; Expr *a, *b; } binary;
        struct { char *name; Expr **args; int nargs; Func *fn; Builtin bi; } call;
    } u;
};

typedef enum {
    ST_LET, ST_ASSIGN, ST_INDEX_ASSIGN, ST_IF, ST_WHILE, ST_CYCLE_N,
    ST_EACH, ST_BREAK, ST_CONTINUE, ST_RETURN, ST_EXPR
} StmtKind;

struct Stmt {
    StmtKind kind;
    int line;
    union {
        struct { char *name; Expr *e; int slot; Type ty; } let;
        struct { char *name; Expr *e; int slot; Type ty; } assign;
        struct { Expr *base; Expr *idx; Expr *val; } iset; /* base EX_VAR list */
        struct {
            Expr **conds; Stmt ***bodies; int *nbodies; int nbr;
            Stmt **else_body; int else_n;
        } ifs;
        struct { Expr *cond; Stmt **body; int n; } whiles;
        struct { Expr *count; Stmt **body; int n; } cyclen;
        struct { char *vname; char *iname; Expr *list; int vslot; int islot;
                 Stmt **body; int n; } each;
        struct { Expr *e; } ret;
        struct { Expr *e; } expr;
    } u;
};

typedef struct {
    char *name;
    Type ty;
    int line;
    int slot;
} Param;

struct Func {
    char *name;
    Param *params;
    int nparams;
    Type ret;
    Stmt **body;
    int nbody;
    int line;
    int is_script;
    int nlocals;
    int codelabel;
    int entry_label;    /* function call entry */
};

typedef struct {
    Func **funcs;       /* all functions; funcs[n-1] may be script */
    int nfuncs;
    Func *script;
    const char *file;
} Program;

/* ── util.c ────────────────────────────────────────────────────────────── */
void die_compile(const char *file, int line, const char *fmt, ...);
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
void xfree(void *p);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* ── lexer.c ───────────────────────────────────────────────────────────── */
TokenList lex_source(const char *src, size_t len, const char *file);
void tokenlist_free(TokenList *tl);

/* ── parser.c ──────────────────────────────────────────────────────────── */
Program *parse_program(const TokenList *tl);

/* ── typecheck.c ───────────────────────────────────────────────────────── */
void typecheck_program(Program *prog);

/* ── codegen.c ─────────────────────────────────────────────────────────── */
int compile_elf(Program *prog, const char *input_name,
                uint8_t **out_buf, size_t *out_len);

#endif /* BXAOT_H */
