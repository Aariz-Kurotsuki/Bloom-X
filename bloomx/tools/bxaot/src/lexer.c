/* lexer.c — Bloom-X subset tokenizer.
 *
 * Newlines are significant (statement separators), so they are emitted as
 * TK_NL.  Comments (// ... and /// ... ///) produce no tokens; a // comment
 * leaves its terminating newline in place.
 */
#include "bxaot.h"
#include <ctype.h>

typedef struct { Token *v; int n, cap; const char *file; } Lexer;

static void push(Lexer *L, Token t) {
    if (L->n == L->cap) {
        L->cap = L->cap ? L->cap * 2 : 64;
        L->v = xrealloc(L->v, (size_t)L->cap * sizeof(Token));
    }
    L->v[L->n++] = t;
}

static int ident_start(int c) { return isalpha((unsigned char)c) || c == '_'; }
static int ident_cont(int c) { return isalnum((unsigned char)c) || c == '_'; }

/* Map a keyword/identifier to its token kind.  Dotted stdlib names such as
 * str.len stay TK_IDENT and are resolved as builtins by name. */
static TokKind keyword(const char *s) {
    if (!strcmp(s, "letx")) return TK_LETX;
    if (!strcmp(s, "func")) return TK_FUNC;
    if (!strcmp(s, "if")) return TK_IF;
    if (!strcmp(s, "elif")) return TK_ELIF;
    if (!strcmp(s, "else")) return TK_ELSE;
    if (!strcmp(s, "cycle")) return TK_CYCLE;
    if (!strcmp(s, "while")) return TK_WHILE;
    if (!strcmp(s, "each")) return TK_EACH;
    if (!strcmp(s, "in")) return TK_IN;
    if (!strcmp(s, "break")) return TK_BREAK;
    if (!strcmp(s, "continue")) return TK_CONTINUE;
    if (!strcmp(s, "true")) return TK_TRUE;
    if (!strcmp(s, "false")) return TK_FALSE;
    if (!strcmp(s, "and")) return TK_AND;
    if (!strcmp(s, "or")) return TK_OR;
    if (!strcmp(s, "not")) return TK_NOT;
    return TK_IDENT;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void append_byte(char **buf, size_t *n, size_t *cap, unsigned char b) {
    if (*n + 1 > *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *buf = xrealloc(*buf, *cap);
    }
    (*buf)[(*n)++] = (char)b;
}

/* Parse a quoted string starting at src[*i] == '"'.  Supports the Bloom-X
 * escapes \n \t \r \\ \" \0 \uXXXX (UTF-8 encoded) and \xNN. */
static void lex_string(Lexer *L, const char *src, size_t len, size_t *i, int line) {
    size_t j = *i + 1;
    char *buf = NULL;
    size_t n = 0, cap = 0;
    if (j + 1 < len && src[j] == '"' && src[j + 1] == '"')
        die_compile(L->file, line, "triple-quoted strings are not supported by bxaot");
    for (;;) {
        if (j >= len || src[j] == '\n')
            die_compile(L->file, line, "unterminated string literal");
        unsigned char c = (unsigned char)src[j++];
        if (c == '"') break;
        if (c == '\\') {
            if (j >= len) die_compile(L->file, line, "unterminated escape sequence");
            unsigned char e = (unsigned char)src[j++];
            switch (e) {
                case 'n': append_byte(&buf, &n, &cap, '\n'); break;
                case 't': append_byte(&buf, &n, &cap, '\t'); break;
                case 'r': append_byte(&buf, &n, &cap, '\r'); break;
                case '0':
                    die_compile(L->file, line, "\\0 is not allowed in a string (Bloom-X strings cannot contain NUL)");
                    break;
                case '\\': append_byte(&buf, &n, &cap, '\\'); break;
                case '"': append_byte(&buf, &n, &cap, '"'); break;
                case 'x': {
                    if (j + 1 >= len) die_compile(L->file, line, "bad \\x escape");
                    int h = hexval((unsigned char)src[j]), l = hexval((unsigned char)src[j + 1]);
                    if (h < 0 || l < 0) die_compile(L->file, line, "bad \\x escape");
                    if (h * 16 + l == 0)
                        die_compile(L->file, line, "\\x00 is not allowed in a string (Bloom-X strings cannot contain NUL)");
                    append_byte(&buf, &n, &cap, (unsigned char)(h * 16 + l));
                    j += 2;
                    break;
                }
                case 'u': {
                    int v = 0;
                    if (j + 4 > len) die_compile(L->file, line, "bad \\u escape");
                    for (int k = 0; k < 4; k++) {
                        int h = hexval((unsigned char)src[j + k]);
                        if (h < 0) die_compile(L->file, line, "bad \\u escape");
                        v = v * 16 + h;
                    }
                    j += 4;
                    if (v == 0)
                        die_compile(L->file, line, "\\u0000 is not allowed in a string (Bloom-X strings cannot contain NUL)");
                    if (v < 0x80) append_byte(&buf, &n, &cap, (unsigned char)v);
                    else if (v < 0x800) {
                        append_byte(&buf, &n, &cap, (unsigned char)(0xC0 | (v >> 6)));
                        append_byte(&buf, &n, &cap, (unsigned char)(0x80 | (v & 0x3F)));
                    } else {
                        append_byte(&buf, &n, &cap, (unsigned char)(0xE0 | (v >> 12)));
                        append_byte(&buf, &n, &cap, (unsigned char)(0x80 | ((v >> 6) & 0x3F)));
                        append_byte(&buf, &n, &cap, (unsigned char)(0x80 | (v & 0x3F)));
                    }
                    break;
                }
                default:
                    die_compile(L->file, line, "unsupported escape sequence '\\%c'", e);
            }
        } else {
            append_byte(&buf, &n, &cap, c);
        }
    }
    Token t = {0};
    t.kind = TK_STR; t.line = line; t.slen = n;
    t.sval = xmalloc(n + 1);
    if (n) memcpy(t.sval, buf, n);
    t.sval[n] = 0;
    xfree(buf);
    push(L, t);
    *i = j;
}

TokenList lex_source(const char *src, size_t len, const char *file) {
    Lexer L = {0};
    L.file = file;
    size_t i = 0;
    int line = 1;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '\n') {
            Token t = {0}; t.kind = TK_NL; t.line = line;
            push(&L, t);
            line++; i++;
            continue;
        }
        /* comments */
        if (c == '/' && i + 1 < len && src[i + 1] == '/') {
            if (i + 2 < len && src[i + 2] == '/') {
                /* multi-line comment: /// ... /// */
                int start_line = line;
                i += 3;
                int closed = 0;
                while (i < len) {
                    if (src[i] == '\n') { line++; i++; continue; }
                    if (src[i] == '/' && i + 2 < len && src[i + 1] == '/' && src[i + 2] == '/') {
                        i += 3; closed = 1; break;
                    }
                    i++;
                }
                if (!closed) die_compile(file, start_line, "unterminated /// comment");
            } else {
                while (i < len && src[i] != '\n') i++;
            }
            continue;
        }
        if (c == '"') { lex_string(&L, src, len, &i, line); continue; }
        if (isdigit(c)) {
            uint64_t v = 0;
            int overflow = 0;
            while (i < len && isdigit((unsigned char)src[i])) {
                unsigned d = (unsigned)(src[i] - '0');
                if (v > (UINT64_C(9223372036854775808) - d) / 10) overflow = 1;
                else v = v * 10 + d;
                i++;
            }
            if (i < len && (ident_start((unsigned char)src[i]) || src[i] == '.'))
                die_compile(file, line, "unsupported numeric literal (only decimal integers are supported)");
            if (overflow || v > UINT64_C(9223372036854775808))
                die_compile(file, line, "integer literal out of 64-bit signed range");
            Token t = {0}; t.kind = TK_INT; t.line = line; t.ival = (int64_t)v;
            t.int_min_mag = (v == UINT64_C(9223372036854775808));
            push(&L, t);
            continue;
        }
        if (ident_start(c)) {
            size_t start = i;
            i++;
            while (i < len) {
                if (ident_cont((unsigned char)src[i])) { i++; continue; }
                /* allow dotted builtin names like str.len / list.push */
                if (src[i] == '.' && i + 1 < len && ident_start((unsigned char)src[i + 1])) {
                    i++;
                    continue;
                }
                break;
            }
            char *word = xstrndup(src + start, i - start);
            Token t = {0}; t.line = line;
            t.kind = keyword(word);
            if (t.kind == TK_IDENT) t.sval = word; else xfree(word);
            push(&L, t);
            continue;
        }
        /* two-character operators */
        if (i + 1 < len) {
            char a = src[i], b = src[i + 1];
            TokKind k = TK_EOF;
            if (a == '<' && b == '|') k = TK_LT;
            else if (a == '|' && b == '>') k = TK_GT;
            else if (a == '<' && b == '=') k = TK_LE;
            else if (a == '>' && b == '=') k = TK_GE;
            else if (a == '=' && b == '=') k = TK_EQEQ;
            else if (a == '!' && b == '=') k = TK_NEQ;
            else if (a == '<' && b == '~') k = TK_RETURN;
            else if (a == '-' && b == '>') k = TK_ARROW;
            else if (a == '/' && b == '[') k = TK_SLASH_BRACKET;
            if (k != TK_EOF) {
                Token t = {0}; t.kind = k; t.line = line;
                push(&L, t);
                i += 2;
                continue;
            }
        }
        TokKind k = TK_EOF;
        switch (c) {
            case '+': k = TK_PLUS; break;
            case '-': k = TK_MINUS; break;
            case '*': k = TK_STAR; break;
            case '/': k = TK_SLASH; break;
            case '%': k = TK_PERCENT; break;
            case '=': k = TK_ASSIGN; break;
            case ':': k = TK_COLON; break;
            case ',': k = TK_COMMA; break;
            case '(': k = TK_LPAREN; break;
            case ')': k = TK_RPAREN; break;
            case '[': k = TK_LBRACKET; break;
            case ']': k = TK_RBRACKET; break;
            default: break;
        }
        if (k != TK_EOF) {
            Token t = {0}; t.kind = k; t.line = line;
            push(&L, t);
            i++;
            continue;
        }
        die_compile(file, line, "unexpected character '%c' (0x%02x)", (c >= 32 && c < 127) ? c : '?', c);
    }
    Token eof = {0}; eof.kind = TK_EOF; eof.line = line;
    push(&L, eof);
    TokenList out = { L.v, L.n, file };
    return out;
}

void tokenlist_free(TokenList *tl) {
    if (!tl) return;
    for (int i = 0; i < tl->n; i++) xfree(tl->toks[i].sval);
    xfree(tl->toks);
    tl->toks = NULL; tl->n = 0;
}
