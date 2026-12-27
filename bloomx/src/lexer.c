/*
 * bloomx/lexer.c
 * Converts raw BloomX source text into a stream of tokens.
 *
 * Stage 11 syntax:
 *   - Interpolated strings use </"..."/> syntax (not f"...")
 *   - Comments: // single-line //  and  /// multi-line ///
 */

#include "lexer.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ─── Helpers ───────────────────────────────────────────────────────────────── */

static char *strndup_local(const char *s, size_t n) {
    char *buf = (char *)bx_malloc(n + 1);
    memcpy(buf, s, n);
    buf[n] = '\0';
    return buf;
}

static char *strdup_local(const char *s) {
    return strndup_local(s, strlen(s));
}

static Token make_token(BloomTokenType type, const char *value, int line, int col) {
    Token t;
    t.type  = type;
    t.value = value ? strdup_local(value) : strdup_local("");
    t.line  = line;
    t.col   = col;
    return t;
}

/* ─── Keyword table ─────────────────────────────────────────────────────────── */
typedef struct { const char *word; BloomTokenType type; } Keyword;

static const Keyword KEYWORDS[] = {
    { "func", TOKEN_FUNC }, { "cycle", TOKEN_CYCLE },
    { "if",    TOKEN_IF    }, { "elif",  TOKEN_ELIF  },
    { "else",  TOKEN_ELSE  },
    { "switch", TOKEN_SWITCH }, { "case", TOKEN_CASE },
    { "while", TOKEN_WHILE },
    { "each",  TOKEN_EACH  }, { "in",    TOKEN_IN    },
    { "true",  TOKEN_TRUE  }, { "false", TOKEN_FALSE },
    { "none",  TOKEN_NONE  },
    { "int",   TOKEN_INT_TYPE   }, { "float", TOKEN_FLOAT_TYPE },
    { "str",   TOKEN_STR_TYPE   }, { "bool",  TOKEN_BOOL_TYPE  },
    { "void",  TOKEN_VOID_TYPE  },
    { "and",    TOKEN_AND    }, { "or",  TOKEN_OR  },
    { "not",    TOKEN_NOT    },
    { "resonate", TOKEN_RESONATE },
    { "foreign",  TOKEN_FOREIGN  },
    { "break",    TOKEN_BREAK    },
    { "continue", TOKEN_CONTINUE },
    { "probe",    TOKEN_PROBE    },
    { "as",       TOKEN_AS       },
    { "pulse",    TOKEN_PULSE    },
    { "try",      TOKEN_TRY      },
    { "catch",    TOKEN_CATCH    },
    { "letx",     TOKEN_LETX     },
    { NULL, 0 }
};

static BloomTokenType lookup_keyword(const char *word) {
    for (int i = 0; KEYWORDS[i].word; i++)
        if (strcmp(KEYWORDS[i].word, word) == 0)
            return KEYWORDS[i].type;
    return TOKEN_IDENTIFIER;
}

/* ─── Lexer constructor / destructor ────────────────────────────────────────── */

Lexer *lexer_new(const char *source) {
    Lexer *l = (Lexer *)bx_malloc(sizeof(Lexer));
    l->src   = source;
    l->pos   = 0;
    l->line  = 1;
    l->col   = 1;
    l->paren_depth = 0;
    l->bracket_depth = 0;

    /* populate line starts */
    l->line_count = 0;
    l->line_starts[l->line_count++] = source;
    for (const char *p = source; *p; p++) {
        if (*p == '\n' && *(p + 1)) {
            if (l->line_count < BX_MAX_LINES)
                l->line_starts[l->line_count++] = p + 1;
        }
    }
    return l;
}

void lexer_free(Lexer *l) {
    if (!l) return;
    bx_free(l);
}

void token_free(Token *t) {
    if (t && t->value) { bx_free(t->value); t->value = NULL; }
}

/* Returns a heap-allocated copy of line N (1-based). Caller must free. */
char *lexer_get_line(Lexer *l, int line_number) {
    if (line_number < 1 || line_number > l->line_count) return NULL;
    const char *start = l->line_starts[line_number - 1];
    const char *end   = start;
    while (*end && *end != '\n') end++;
    size_t len = (size_t)(end - start);
    /* Raw malloc here: lexer_get_line is called while printing error
       diagnostics, so it must never longjmp back into error handling. */
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, start, len);
    copy[len] = '\0';
    return copy;
}

/* ─── Character helpers ─────────────────────────────────────────────────────── */

static char cur(Lexer *l)  { return l->src[l->pos]; }
static char peek(Lexer *l) { return l->src[l->pos] ? l->src[l->pos + 1] : '\0'; }

static void adv(Lexer *l) {
    if (l->src[l->pos]) {
        if (l->src[l->pos] == '\n') {
            l->col = 1;
        } else {
            l->col++;
        }
        l->pos++;
    }
}

/* Fast-path space skipper — spaces and tabs are never '\n', so we can
   directly advance pos+col without the newline branch inside adv(). */
static void skip_spaces(Lexer *l) {
    while (l->src[l->pos] == ' ' || l->src[l->pos] == '\t') {
        l->col++;
        l->pos++;
    }
}

static void skip_single_line_comment(Lexer *l) {
    adv(l); adv(l); /* consume opening '//' */
    while (cur(l) && cur(l) != '\n') {
        if (cur(l) == '/' && peek(l) == '/') {
            adv(l); adv(l);
            return;
        }
        adv(l);
    }
}

/* /// ... /// — multi-line comment closed by the next '///'. */
static void skip_triple_slash_comment(Lexer *l) {
    int start_line = l->line;
    int start_col  = l->col;
    adv(l); adv(l); adv(l); /* consume opening '///' */
    while (cur(l)) {
        if (cur(l) == '/' && l->src[l->pos + 1] == '/' && l->src[l->pos + 2] == '/') {
            adv(l); adv(l); adv(l); /* consume closing '///' */
            return;
        }
        adv(l);
    }
    error_lexer(start_line, start_col, "unterminated multi-line comment (missing closing '///')");
}

static void skip_multi_line_comment(Lexer *l) {
    int start_line = l->line;
    int start_col  = l->col;
    adv(l); adv(l); /* consume opening '//' */

    while (cur(l)) {
        if (cur(l) == '\n') {
            l->line++;
            adv(l);
            /* Check for \ terminator on its own line (optionally followed by spaces) */
            int save_pos = l->pos;
            int save_col = l->col;
            while (cur(l) == ' ' || cur(l) == '\t') { adv(l); }
            if (cur(l) == '\\') {
                adv(l); /* consume backslash */
                /* Check if rest of line is only whitespace */
                int p = l->pos;
                while (l->src[p] == ' ' || l->src[p] == '\t') { p++; }
                if (l->src[p] == '\n' || l->src[p] == '\0') {
                    return;
                }
                /* Not a terminator, backtrack */
                l->pos = save_pos;
                l->col = save_col;
            }
            continue;
        }
        adv(l);
    }
    error_lexer(start_line, start_col, "unterminated multi-line comment");
}

/* ─── String escapes ────────────────────────────────────────────────────────── */

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int utf8_encode(unsigned cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Decode one escape sequence.  On entry l->pos points at the character after
   the backslash; on return l is positioned past the whole sequence.  Writes
   1..4 bytes to out and returns how many.  Dies with a lexer error on an
   unknown or malformed escape. */
static int lex_escape(Lexer *l, int line, int col, char *scratch, char out[4]) {
    char c = cur(l);
    switch (c) {
        case 'n':  out[0] = '\n'; adv(l); return 1;
        case 't':  out[0] = '\t'; adv(l); return 1;
        case 'r':  out[0] = '\r'; adv(l); return 1;
        case '"':  out[0] = '"';  adv(l); return 1;
        case '\'': out[0] = '\''; adv(l); return 1;
        case '/':  out[0] = '/';  adv(l); return 1;   /* JSON-style \/ */
        case '\\': out[0] = '\\'; adv(l); return 1;
        case '\n': l->line++; adv(l); return 0;  /* line continuation */
        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7': {
            /* C-style octal escape: up to three octal digits (\033, \0, ...) */
            int v = 0, cnt = 0;
            while (cnt < 3 && cur(l) >= '0' && cur(l) <= '7') {
                v = v * 8 + (cur(l) - '0');
                adv(l);
                cnt++;
            }
            if (v == 0) {
                bx_free(scratch);
                error_lexer(line, col, "octal escape \\0 is not allowed in a string (strings cannot contain NUL)");
            }
            if (v > 255) {
                bx_free(scratch);
                error_lexer(line, col, "octal escape out of range (maximum is \\377)");
            }
            out[0] = (char)v;
            return 1;
        }
        case 'x': {
            int h1 = hex_digit(l->src[l->pos + 1]);
            int h2 = hex_digit(l->src[l->pos + 2]);
            if (h1 < 0 || h2 < 0) {
                bx_free(scratch);
                error_lexer(line, col, "invalid \\x escape (expected two hex digits)");
            }
            int v = h1 * 16 + h2;
            if (v == 0) {
                bx_free(scratch);
                error_lexer(line, col, "\\x00 is not allowed in a string (strings cannot contain NUL)");
            }
            out[0] = (char)v;
            adv(l); adv(l); adv(l);
            return 1;
        }
        case 'u': {
            unsigned cp = 0;
            for (int k = 1; k <= 4; k++) {
                int h = hex_digit(l->src[l->pos + k]);
                if (h < 0) {
                    bx_free(scratch);
                    error_lexer(line, col, "invalid \\u escape (expected four hex digits)");
                }
                cp = cp * 16u + (unsigned)h;
            }
            adv(l);
            for (int k = 0; k < 4; k++) adv(l);
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                /* High surrogate: must be followed by \uDC00..\uDFFF */
                unsigned lo = 0;
                int ok = (l->src[l->pos] == '\\' && l->src[l->pos + 1] == 'u');
                for (int k = 2; ok && k < 6; k++) {
                    int h = hex_digit(l->src[l->pos + k]);
                    if (h < 0) ok = 0;
                    else lo = lo * 16u + (unsigned)h;
                }
                if (!ok || lo < 0xDC00 || lo > 0xDFFF) {
                    bx_free(scratch);
                    error_lexer(line, col, "unpaired high surrogate in \\u escape");
                }
                adv(l); adv(l);
                for (int k = 0; k < 4; k++) adv(l);
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                bx_free(scratch);
                error_lexer(line, col, "unpaired low surrogate in \\u escape");
            }
            if (cp == 0) {
                bx_free(scratch);
                error_lexer(line, col, "\\u0000 is not allowed in a string (strings cannot contain NUL)");
            }
            return utf8_encode(cp, out);
        }
        default:
            bx_free(scratch);
            error_lexer(line, col, "unknown escape sequence '\\%c'", c ? c : '?');
    }
    return 0; /* not reached */
}

/* ─── String literal ────────────────────────────────────────────────────────── */

static Token lex_string(Lexer *l) {
    int line = l->line;
    int col  = l->col;
    /* """...""" may span lines; "..." may not */
    volatile int triple = (peek(l) == '"' && l->src[l->pos + 2] == '"');
    adv(l); /* skip opening quote */
    if (triple) { adv(l); adv(l); }

    /* buf grows by bx_realloc, which raises an uncatchable memory-limit
       longjmp when the budget is exhausted.  Free the partial buffer before
       unwinding so an aborted parse (e.g. inside an import) leaks nothing. */
    volatile size_t cap = 64, len = 0;
    char *volatile buf = NULL;
    ErrorGuard sg;
    error_guard_push(&sg);
    if (setjmp(sg.jmp) != 0) {
        error_guard_pop(&sg);
        if (buf) bx_free((void *)buf);
        error_rethrow();
    }
    buf = (char *)bx_malloc(cap);

    while (cur(l)) {
        char c = cur(l);
        if (c == '"') {
            if (!triple) break;
            /* close on the last three quotes of a run, so content may end in '"' */
            if (peek(l) == '"' && l->src[l->pos + 2] == '"' && l->src[l->pos + 3] != '"')
                break;
        }
        if (c == '\n') {
            if (!triple) {
                bx_free(buf);
                error_lexer(line, col, "unterminated string literal");
            }
            l->line++;
        }
        if (c == '\r' && triple && peek(l) == '\n') { adv(l); continue; }
        if (c == '\\') {
            adv(l);
            char esc[4];
            int n = lex_escape(l, line, col, buf, esc);
            if (len + (size_t)n + 1 > cap) {
                while (len + (size_t)n + 1 > cap) cap *= 2;
                buf = (char *)bx_realloc((void *)buf, cap);
            }
            memcpy((char *)buf + len, esc, (size_t)n);
            len += (size_t)n;
            continue;
        }
        if (len + 1 >= cap) { cap *= 2; buf = (char *)bx_realloc((void *)buf, cap); }
        ((char *)buf)[len++] = c;
        adv(l);
    }
    ((char *)buf)[len] = '\0';
    if (triple) {
        if (!cur(l)) {
            bx_free(buf);
            error_lexer(line, col, "unterminated multi-line string literal");
        }
        adv(l); adv(l); adv(l);
    } else {
        if (cur(l) != '"') {
            bx_free(buf);
            error_lexer(line, col, "unterminated string literal");
        }
        adv(l);
    }

    Token t;
    t.type  = TOKEN_STRING_LIT;
    t.value = (char *)buf;
    t.line  = line;
    t.col   = col;
    error_guard_pop(&sg);   /* t now owns buf */
    return t;
}

/* ─── Number literal ────────────────────────────────────────────────────────── */

static Token lex_number(Lexer *l) {
    int line  = l->line;
    int col   = l->col;
    int start = l->pos;
    int is_float = 0;

    while (isdigit((unsigned char)cur(l))) adv(l);
    if (cur(l) == '.' && isdigit((unsigned char)peek(l))) {
        is_float = 1;
        adv(l);
        while (isdigit((unsigned char)cur(l))) adv(l);
    }

    /* Scientific notation: [eE][+-]?[0-9]+  — always produces a float */
    if (cur(l) == 'e' || cur(l) == 'E') {
        is_float = 1;
        adv(l);
        if (cur(l) == '+' || cur(l) == '-') adv(l);
        if (isdigit((unsigned char)cur(l))) {
            while (isdigit((unsigned char)cur(l))) adv(l);
        } else {
            /* Backtrack — not scientific notation after all */
            /* Let the token just be the number; the e/E will be parsed separately */
        }
    }

    char *val = strndup_local(l->src + start, l->pos - start);
    Token t;
    t.type  = is_float ? TOKEN_NUMBER_FLOAT : TOKEN_NUMBER_INT;
    t.value = val;
    t.line  = line;
    t.col   = col;
    return t;
}

/* ─── Interpolated string </"..."/> ─────────────────────────────────────────── */

static Token lex_fstring_v2(Lexer *l, int line, int col) {
    adv(l); /* skip the opening " */

    /* See lex_string(): buf grows by bx_realloc and must not leak if the
       memory limit aborts the parse mid-string. */
    volatile size_t cap = 64, len = 0;
    int closed = 0;
    char *volatile buf = NULL;
    ErrorGuard sg;
    error_guard_push(&sg);
    if (setjmp(sg.jmp) != 0) {
        error_guard_pop(&sg);
        if (buf) bx_free((void *)buf);
        error_rethrow();
    }
    buf = (char *)bx_malloc(cap);

    while (cur(l)) {
        /* check for closing "/> */
        if (cur(l) == '"' &&
            l->src[l->pos + 1] == '/' &&
            l->src[l->pos + 2] == '>') {
            adv(l); adv(l); adv(l); /* consume " / > */
            closed = 1;
            break;
        }
        if (cur(l) == '\n') {
            bx_free(buf);
            error_lexer(line, col,
                "unterminated interpolated string — missing closing \"/>\"");
        }
        char c = cur(l);
        if (c == '\\') {
            adv(l);
            char esc[4];
            int n = lex_escape(l, line, col, buf, esc);
            if (len + (size_t)n + 1 > cap) {
                while (len + (size_t)n + 1 > cap) cap *= 2;
                buf = (char *)bx_realloc((void *)buf, cap);
            }
            memcpy((char *)buf + len, esc, (size_t)n);
            len += (size_t)n;
            continue;
        }
        if (len + 1 >= cap) { cap *= 2; buf = (char *)bx_realloc((void *)buf, cap); }
        ((char *)buf)[len++] = c;
        adv(l);
    }
    ((char *)buf)[len] = '\0';
    if (!closed) {
        bx_free(buf);
        error_lexer(line, col,
            "unterminated interpolated string — missing closing \"/>\"");
    }

    Token t;
    t.type  = TOKEN_FSTRING;
    t.value = (char *)buf;
    t.line  = line;
    t.col   = col;
    error_guard_pop(&sg);   /* t now owns buf */
    return t;
}

/* ─── Identifier / keyword ──────────────────────────────────────────────────── */

static Token lex_ident(Lexer *l) {
    int line  = l->line;
    int col   = l->col;
    int start = l->pos;

    while (isalnum((unsigned char)cur(l)) || cur(l) == '_') adv(l);

    char *val   = strndup_local(l->src + start, l->pos - start);
    BloomTokenType t = lookup_keyword(val);
    Token tok;
    tok.type  = t;
    tok.value = val;
    tok.line  = line;
    tok.col   = col;
    return tok;
}

/* ─── Main tokenizer ────────────────────────────────────────────────────────── */

Token lexer_next_token(Lexer *l) {
top:
    skip_spaces(l);

    if (!cur(l))
        return make_token(TOKEN_EOF, "", l->line, l->col);

    /* Treat CRLF as a single newline (Windows line endings). */
    if (cur(l) == '\r' && peek(l) == '\n') {
        adv(l);
    }

    int line = l->line;
    int col  = l->col;
    char c   = cur(l);

    if (c == '\n') {
        adv(l);
        l->line++;
        /* Skip newlines inside expressions (paren or list literal context) */
        if (l->paren_depth > 0 || l->bracket_depth > 0) {
            goto top;
        }
        return make_token(TOKEN_NEWLINE, "\\n", line, col);
    }

    /* Comments */
    if (c == '/' && peek(l) == '/') {
        /* /// ... /// — multi-line comment (documented form) */
        if (l->src[l->pos + 2] == '/') {
            skip_triple_slash_comment(l);
            goto top;
        }
        /* slash-star style multi-line comment (closed by a backslash line) */
        if (l->src[l->pos + 2] == '*') {
            skip_multi_line_comment(l);
            goto top;
        }
        /* Everything else // is single-line comment */
        skip_single_line_comment(l);
        goto top;
    }

    if (c == '"') return lex_string(l);
    if (isdigit((unsigned char)c)) return lex_number(l);
    if (isalpha((unsigned char)c) || c == '_') return lex_ident(l);

    adv(l);
    switch (c) {
        case '+': return make_token(TOKEN_PLUS,     "+",  line, col);
        case '*': return make_token(TOKEN_STAR,     "*",  line, col);
        case '%': return make_token(TOKEN_PERCENT,  "%",  line, col);
        case ',': return make_token(TOKEN_COMMA,    ",",  line, col);
        case '.': return make_token(TOKEN_DOT,      ".",  line, col);
        case '&': return make_token(TOKEN_AMP,      "&",  line, col);
        case '(':
            l->paren_depth++;
            return make_token(TOKEN_LPAREN,   "(",  line, col);
        case ')':
            l->paren_depth--;
            return make_token(TOKEN_RPAREN,   ")",  line, col);
        case '[': return make_token(TOKEN_LBRACKET, "[",  line, col);
        case ']':
            if (l->bracket_depth > 0) l->bracket_depth--;
            return make_token(TOKEN_RBRACKET, "]",  line, col);
        case '{': return make_token(TOKEN_LBRACE, "{",  line, col);
        case '}': return make_token(TOKEN_RBRACE, "}",  line, col);
        case '#': return make_token(TOKEN_HASH, "#", line, col);
        case ':':
            if (cur(l) == '>') { adv(l); return make_token(TOKEN_PUSH_INTO, ":>", line, col); }
            return make_token(TOKEN_COLON, ":", line, col);

        case '-':
            if (cur(l) == '>') { adv(l); return make_token(TOKEN_ARROW, "->", line, col); }
            return make_token(TOKEN_MINUS, "-", line, col);

        case '/':
            if (cur(l) == '[') {
                l->bracket_depth++;
                return make_token(TOKEN_SLASH_PREFIX, "/[", line, col);
            }
            return make_token(TOKEN_SLASH, "/", line, col);

        case '=':
            if (cur(l) == '=') { adv(l); return make_token(TOKEN_EQEQ, "==", line, col); }
            return make_token(TOKEN_EQ, "=", line, col);

        case '!':
            if (cur(l) == '=') { adv(l); return make_token(TOKEN_NEQ, "!=", line, col); }
            break;

        case '<':
            if (cur(l) == '=') { adv(l); return make_token(TOKEN_LTE, "<=", line, col); }
            if (cur(l) == '|') { adv(l); return make_token(TOKEN_LT_PIPE, "<|", line, col); }
            if (cur(l) == '~') { adv(l); return make_token(TOKEN_ARROW_EMIT, "<~", line, col); }
            if (cur(l) == '/') {
                adv(l); /* consume '/' */
                if (cur(l) == '>') {
                    adv(l);
                    return make_token(TOKEN_EXIT, "</>", line, col);
                }
                if (cur(l) == '"') {
                    /* </" starts an interpolated string */
                    return lex_fstring_v2(l, line, col);
                }
            }
            error_lexer(line, col,
                "unexpected character '<' — BloomX compares with <| and |> (there is no bare < or >)");
            break;

        case '|':
            if (cur(l) == '>') { adv(l); return make_token(TOKEN_PIPE_GT, "|>", line, col); }
            break;

        case '?':
            if (cur(l) == '?') { adv(l); return make_token(TOKEN_NULLISH, "??", line, col); }
            break;

        case '@':
            /* adv(l) above already consumed the '@'; match the rest here. */
            if (strncmp(l->src + l->pos, "throttle", 8) == 0 &&
                (l->src[l->pos + 8] == ' ' || l->src[l->pos + 8] == '\t' ||
                 l->src[l->pos + 8] == '\n' || l->src[l->pos + 8] == '\r' ||
                 l->src[l->pos + 8] == '\0')) {
                for (int i = 0; i < 8; i++) adv(l);
                return make_token(TOKEN_THROTTLE, "@throttle", line, col);
            }
            break;

        case '>':
            if (cur(l) == '=') { adv(l); return make_token(TOKEN_GTE, ">=", line, col); }
            break;

        case '\'':
            error_lexer(line, col,
                "unexpected character ''' — strings use double quotes in BloomX");
            break;

        case ';':
            error_lexer(line, col,
                "unexpected character ';' — BloomX has no semicolons; separate statements with newlines");
            break;

        default: break;
    }

    char err_msg[32];
    snprintf(err_msg, sizeof(err_msg), "unexpected character '%c'", c);
    error_lexer(line, col, "%s", err_msg);
    return make_token(TOKEN_ERROR, "", line, col); /* unreachable */
}

/* ─── Debug ─────────────────────────────────────────────────────────────────── */

const char *token_type_name(BloomTokenType t) {
    switch (t) {
        case TOKEN_FUNC:         return "FUNC";
        case TOKEN_CYCLE:        return "CYCLE";
        case TOKEN_RESONATE:     return "RESONATE";
        case TOKEN_FOREIGN:      return "FOREIGN";
        case TOKEN_IF:           return "IF";
        case TOKEN_ELIF:         return "ELIF";
        case TOKEN_ELSE:         return "ELSE";
        case TOKEN_SWITCH:       return "SWITCH";
        case TOKEN_CASE:         return "CASE";
        case TOKEN_WHILE:        return "WHILE";
        case TOKEN_EACH:         return "EACH";
        case TOKEN_IN:           return "IN";
        case TOKEN_TRUE:         return "TRUE";
        case TOKEN_FALSE:        return "FALSE";
        case TOKEN_NONE:         return "NONE";
        case TOKEN_BREAK:        return "BREAK";
        case TOKEN_CONTINUE:     return "CONTINUE";
        case TOKEN_PROBE:        return "PROBE";
        case TOKEN_AS:           return "AS";
        case TOKEN_FROM:         return "FROM";
        case TOKEN_PULSE:        return "PULSE";
        case TOKEN_TRY:          return "TRY";
        case TOKEN_CATCH:        return "CATCH";
        case TOKEN_THROTTLE:     return "THROTTLE";
        case TOKEN_LETX:         return "LETX";
        case TOKEN_PUSH_INTO:    return "PUSH_INTO";
        case TOKEN_INT_TYPE:     return "INT_TYPE";
        case TOKEN_FLOAT_TYPE:   return "FLOAT_TYPE";
        case TOKEN_STR_TYPE:     return "STR_TYPE";
        case TOKEN_BOOL_TYPE:    return "BOOL_TYPE";
        case TOKEN_VOID_TYPE:    return "VOID_TYPE";
        case TOKEN_NUMBER_INT:   return "NUMBER_INT";
        case TOKEN_NUMBER_FLOAT: return "NUMBER_FLOAT";
        case TOKEN_STRING_LIT:   return "STRING_LIT";
        case TOKEN_FSTRING:      return "FSTRING";
        case TOKEN_IDENTIFIER:   return "IDENTIFIER";
        case TOKEN_PLUS:         return "PLUS";
        case TOKEN_MINUS:        return "MINUS";
        case TOKEN_STAR:         return "STAR";
        case TOKEN_SLASH:        return "SLASH";
        case TOKEN_PERCENT:      return "PERCENT";
        case TOKEN_EQ:           return "EQ";
        case TOKEN_EQEQ:         return "EQEQ";
        case TOKEN_NEQ:          return "NEQ";
        case TOKEN_LT_PIPE:      return "LT_PIPE";
        case TOKEN_PIPE_GT:      return "PIPE_GT";
        case TOKEN_LTE:          return "LTE";
        case TOKEN_GTE:          return "GTE";
        case TOKEN_AND:          return "AND";
        case TOKEN_OR:           return "OR";
        case TOKEN_NOT:          return "NOT";
        case TOKEN_LPAREN:       return "LPAREN";
        case TOKEN_RPAREN:       return "RPAREN";
        case TOKEN_LBRACKET:     return "LBRACKET";
        case TOKEN_RBRACKET:     return "RBRACKET";
        case TOKEN_LBRACE:       return "LBRACE";
        case TOKEN_RBRACE:       return "RBRACE";
        case TOKEN_HASH:         return "HASH";
        case TOKEN_COLON:        return "COLON";
        case TOKEN_ARROW:        return "ARROW";
        case TOKEN_ARROW_EMIT:   return "ARROW_EMIT";
        case TOKEN_COMMA:        return "COMMA";
        case TOKEN_DOT:          return "DOT";
        case TOKEN_AMP:          return "AMP";
        case TOKEN_NEWLINE:      return "NEWLINE";
        case TOKEN_EXIT:         return "EXIT";
        case TOKEN_SLASH_PREFIX: return "SLASH_PREFIX";
        case TOKEN_EOF:          return "EOF";
        case TOKEN_ERROR:        return "ERROR";
        default:                 return "UNKNOWN";
    }
}
