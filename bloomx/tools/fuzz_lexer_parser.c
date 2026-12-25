/*
 * tools/fuzz_lexer_parser.c — libFuzzer harness for the BloomX lexer + parser.
 *
 * Build (clang, libFuzzer + ASan/UBSan):
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
 *       -Isrc -o bloomx_fuzz_lexer_parser tools/fuzz_lexer_parser.c \
 *       src/lexer.c src/parser.c
 *
 * The harness supplies its own quiet error_* stubs so malformed inputs do not
 * print diagnostics or spam fuzzer output. Inputs are lexed token-by-token
 * first, then parsed and freed; lexer/parser errors longjmp back to the
 * harness, matching the interpreter's error-recovery path.
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "error.h"
#include "lexer.h"
#include "parser.h"

/* Globals normally defined in error.c. */
jmp_buf g_bx_err_jmp;
jmp_buf *g_bx_try_jmps = NULL;
int      g_bx_try_depth = -1;
char     g_bx_last_error[512] = {0};
int      g_bx_had_error = 0;
Lexer   *g_last_lexer = NULL;

/* Pointers to the active allocations so the longjmp recovery path can free
   them instead of leaking on every malformed fuzz input. */
static Lexer  *g_active_lexer = NULL;
static Parser *g_active_parser = NULL;

BX_NORETURN static void fuzz_error(int line, int col, const char *fmt, va_list ap) {
    (void)line; (void)col; (void)fmt;
    va_end(ap);
    g_bx_had_error = 1;
    /* Longjmp terminates the current lex/parse stage. */
    longjmp(g_bx_err_jmp, 1);
}

void error_lexer(int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fuzz_error(line, col, fmt, ap);
}

void error_parser(int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fuzz_error(line, col, fmt, ap);
}

void error_compile(int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fuzz_error(line, col, fmt, ap);
}

void error_runtime(VM *vm, int line, int col, const char *fmt, ...) {
    (void)vm;
    va_list ap;
    va_start(ap, fmt);
    fuzz_error(line, col, fmt, ap);
}

/* Checked allocation helpers normally provided by error.c; the fuzz harness
   links lexer/parser without error.c, so route failures through the same
   longjmp recovery path. */
BX_NORETURN static void fuzz_oom(void) {
    g_bx_had_error = 1;
    longjmp(g_bx_err_jmp, 1);
}

void *bx_malloc(size_t n) {
    if (n > (size_t)BX_MAX_ALLOC_BYTES) fuzz_oom();
    void *p = malloc(n ? n : 1);
    if (!p) fuzz_oom();
    return p;
}

void *bx_calloc(size_t n, size_t size) {
    if (n != 0 && size > (size_t)BX_MAX_ALLOC_BYTES / n) fuzz_oom();
    size_t total = n * size;
    if (total > (size_t)BX_MAX_ALLOC_BYTES) fuzz_oom();
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) fuzz_oom();
    return p;
}

void *bx_realloc(void *ptr, size_t n) {
    if (n > (size_t)BX_MAX_ALLOC_BYTES) fuzz_oom();
    void *p = realloc(ptr, n ? n : 1);
    if (!p) fuzz_oom();
    return p;
}

char *bx_strdup(const char *s) {
    size_t len = strlen(s);
    char *p = (char *)bx_malloc(len + 1);
    memcpy(p, s, len + 1);
    return p;
}

static void fuzz_lex(const char *src, size_t size) {
    if (setjmp(g_bx_err_jmp) != 0) {
        if (g_active_lexer) {
            lexer_free(g_active_lexer);
            g_active_lexer = NULL;
        }
        g_last_lexer = NULL;
        g_bx_had_error = 0;
        return;
    }
    Lexer *l = lexer_new(src);
    g_active_lexer = l;
    g_last_lexer = l;
    for (size_t i = 0; i <= size; i++) {
        Token t = lexer_next_token(l);
        BloomTokenType type = t.type;
        token_free(&t);
        if (type == TOKEN_EOF) break;
    }
    lexer_free(l);
    g_active_lexer = NULL;
    g_last_lexer = NULL;
    g_bx_had_error = 0;
}

static void fuzz_parse(const char *src) {
    if (setjmp(g_bx_err_jmp) != 0) {
        if (g_active_parser) {
            parser_free(g_active_parser);
            g_active_parser = NULL;
        }
        if (g_active_lexer) {
            lexer_free(g_active_lexer);
            g_active_lexer = NULL;
        }
        g_last_lexer = NULL;
        g_bx_had_error = 0;
        return;
    }
    Lexer *l = lexer_new(src);
    g_active_lexer = l;
    g_last_lexer = l;
    Parser *p = parser_new(l);
    g_active_parser = p;
    ASTNode *ast = parser_parse(p);
    if (!p->had_error) ast_free(ast);
    parser_free(p);
    g_active_parser = NULL;
    lexer_free(l);
    g_active_lexer = NULL;
    g_last_lexer = NULL;
    g_bx_had_error = 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (1u << 20)) return 0;

    char *src = (char *)malloc(size + 1);
    if (!src) return 0;
    memcpy(src, data, size);
    src[size] = '\0';

    /* Treat embedded NUL bytes as end-of-source, like the interpreter does. */
    if (memchr(data, '\0', size) != NULL) {
        free(src);
        return 0;
    }

    fuzz_lex(src, size);
    fuzz_parse(src);

    free(src);
    return 0;
}
