#ifndef LEXER_H
#define LEXER_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ─── Token Types ──────────────────────────────────────────────────────────── */
typedef enum {
    /* Keywords */
    TOKEN_FUNC, TOKEN_CYCLE, TOKEN_RESONATE, TOKEN_FOREIGN,
    TOKEN_IF, TOKEN_ELIF, TOKEN_ELSE,
    TOKEN_SWITCH, TOKEN_CASE,
    TOKEN_WHILE, TOKEN_EACH, TOKEN_IN,
    TOKEN_TRUE, TOKEN_FALSE, TOKEN_NONE,
    TOKEN_BREAK,
    TOKEN_CONTINUE,
    TOKEN_PROBE,
    TOKEN_AS,
    TOKEN_FROM,
    TOKEN_PULSE,
    TOKEN_TRY,
    TOKEN_CATCH,
    TOKEN_THROTTLE,  /* @throttle loop hint */
    TOKEN_LETX,      /* letx keyword */

    /* Type keywords */
    TOKEN_INT_TYPE, TOKEN_FLOAT_TYPE, TOKEN_STR_TYPE,
    TOKEN_BOOL_TYPE, TOKEN_VOID_TYPE,

    /* Literals */
    TOKEN_NUMBER_INT, TOKEN_NUMBER_FLOAT,
    TOKEN_STRING_LIT, TOKEN_FSTRING, TOKEN_IDENTIFIER,

    /* Arithmetic operators */
    TOKEN_PLUS, TOKEN_MINUS, TOKEN_STAR, TOKEN_SLASH, TOKEN_PERCENT,

    /* Comparison operators */
    TOKEN_EQ,    /* = */
    TOKEN_EQEQ,  /* == */
    TOKEN_NEQ,   /* != */
    TOKEN_LT_PIPE,   /* <| */
    TOKEN_PIPE_GT,   /* |> */
    TOKEN_LTE,   /* <= */
    TOKEN_GTE,   /* >= */

    /* Logical operators */
    TOKEN_AND, TOKEN_OR, TOKEN_NOT,
    TOKEN_NULLISH,   /* ?? null coalescing operator */

    TOKEN_PUSH_INTO, /* :> smart push operator */

    /* Symbols */
    TOKEN_LPAREN,    /* ( */
    TOKEN_RPAREN,    /* ) */
    TOKEN_LBRACKET,  /* [ */
    TOKEN_RBRACKET,  /* ] */
    TOKEN_LBRACE,    /* { */
    TOKEN_RBRACE,    /* } */
    TOKEN_HASH,      /* # */
    TOKEN_COLON,     /* : */
    TOKEN_ARROW,     /* -> */
    TOKEN_ARROW_EMIT,/* <~ */
    TOKEN_COMMA,     /* , */
    TOKEN_DOT,       /* . */
    TOKEN_AMP,       /* & (Gate 3a: out-parameter variable reference) */

    /* Structure */
    TOKEN_NEWLINE,
    TOKEN_EXIT,          /* </> */
    TOKEN_SLASH_PREFIX,  /* / immediately before '[' (list literal) */

    TOKEN_EOF,
    TOKEN_ERROR
} BloomTokenType;

/* ─── Token ─────────────────────────────────────────────────────────────────── */
typedef struct {
    BloomTokenType  type;
    char      *value;  /* heap-allocated string; owned by the token */
    int        line;
    int        col;    /* column number (1-based) */
} Token;

/* ─── Lexer state ───────────────────────────────────────────────────────────── */
#define BX_MAX_LINES 4096

typedef struct {
    const char *src;          /* full source text (not owned) */
    int         pos;          /* current character index */
    int         line;         /* current line number (1-based) */
    int         col;          /* current column  (1-based) */
    const char *line_starts[BX_MAX_LINES]; /* pointer to start of each line */
    int         line_count;
    int         paren_depth;  /* depth of nested ( ) expressions */
    int         bracket_depth; /* depth of nested /[ ] list literals */
} Lexer;

/* ─── Public API ────────────────────────────────────────────────────────────── */
Lexer *lexer_new(const char *source);
Token  lexer_next_token(Lexer *l);
void   lexer_free(Lexer *l);
void   token_free(Token *t);

/* Returns a heap-allocated copy of line N (1-based). Caller must free. */
char *lexer_get_line(Lexer *l, int line_number);

/* Human-readable name for a BloomTokenType (for debugging / REPL). */
const char *token_type_name(BloomTokenType t);

#endif /* LEXER_H */
