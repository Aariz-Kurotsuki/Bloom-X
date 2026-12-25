/*
 * bloomx/main.c — v1.5.1.0
 *
 *   bloomx script.bx   →  compile + run a .bx file via the VM
 *   bloomx             →  interactive REPL backed by the VM
 *
 * Error recovery
 * --------------
 *   All BloomX error functions call longjmp(g_bx_err_jmp, 1).
 *   run_file:  longjmp → exit(1)
 *   run_repl:  longjmp → recover and prompt again (env persists)
 *
 * REPL design
 * -----------
 *   - A single global Env persists across all inputs.
 *   - Each input is compiled into a temporary Chunk, run, then freed.
 *   - Single-line inputs run immediately; block-opening lines (ending ':')
 *     buffer until a blank line closes the block.
 *   - The result of the last expression is auto-printed (none is silent).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <libgen.h>

#include "error.h"
#include "lexer.h"
#include "parser.h"
#include "env.h"
#include "vm.h"
#include "version.h"
#include "repl_history.h"
#include "bxcache.h"
#include "status.h"
#ifndef _WIN32
#include <unistd.h>
#include <termios.h>
#endif

/* ─── Developer flags (--debug / --check / --profile) ──────────────────────── */
static int g_cli_debug   = 0;   /* dump compiled bytecode to stderr, then run   */
static int g_cli_check   = 0;   /* parse + compile only; never execute          */
static int g_cli_profile = 0;   /* print function/opcode profile report to stderr */

/* ─── Global lexer pointer (used by error.c for source snippets) ─────────── */
/* Defined in error.c as: Lexer *g_last_lexer = NULL;                         */
/* We set it here after every lexer_new() call.                                */

/* ─── Helpers ───────────────────────────────────────────────────────────────── */

static char *load_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "bloomx: cannot open '%s'\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *buf = (char *)bx_malloc(size + 1);
    size_t n = fread(buf, 1, size, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static int leading_spaces(const char *line) {
    int n = 0;
    while (line[n] == ' ' || line[n] == '\t') n++;
    return n;
}

static int ends_with_colon(const char *line) {
    int len = (int)strlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) len--;
    return len > 0 && line[len - 1] == ':';
}

static int bracket_delta(const char *line) {
    int d = 0;
    int in_string = 0;      /* inside "..." */
    int in_fstring = 0;     /* inside </"..."/> */
    
    for (int i = 0; line[i]; i++) {
        /* Check for fstring start </" */
        if (line[i] == '<' && line[i+1] == '/' && line[i+2] == '"') {
            in_fstring = 1;
            i += 2;  /* skip past </" */
            continue;
        }
        
        /* Check for fstring end "/> */
        if (in_fstring && line[i] == '"' && line[i+1] == '/' && line[i+2] == '>') {
            in_fstring = 0;
            i += 2;  /* skip past "/> */
            continue;
        }
        
        /* Check for regular string start/end */
        if (!in_fstring && line[i] == '"') {
            in_string = !in_string;
            continue;
        }
        
        /* Only count brackets when not inside any string */
        if (!in_string && !in_fstring) {
            if (line[i] == '[') d++;
            else if (line[i] == ']') d--;
        }
    }
    return d;
}

/* ─── File runner ───────────────────────────────────────────────────────────── */

static void run_file(const char *path, int script_argc, char **script_argv) {
    if (setjmp(g_bx_err_jmp) != 0) {
        if (g_cli_profile) vm_profile_report(stderr);
        env_free_chain(g_bx_current_env);
        g_bx_current_env = NULL;
        exit(1);
    }

    char    *volatile src = NULL;
    Lexer   *volatile l   = NULL;
    Parser  *volatile p   = NULL;
    ASTNode *volatile ast = NULL;
    int      volatile parsed = 0;
    Chunk chunk;
    chunk_init(&chunk);
    char   **volatile source_lines = NULL;
    int      volatile line_count = 0;
    char    *volatile script_dir = NULL;

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        if (parsed) {
            if (ast) ast_free((ASTNode *)ast);
            if (p) parser_free((Parser *)p);
        } else {
            /* Uncommitted parse: parser owns every partial AST allocation. */
            if (p) parser_free((Parser *)p);
        }
        if (l) lexer_free((Lexer *)l);
        g_last_lexer = NULL;
        bx_free((void *)src);
        chunk_free(&chunk);
        if (source_lines) {
            for (int i = 0; i < line_count; i++)
                free(source_lines[i]);
            bx_free(source_lines);
        }
        bx_free((void *)script_dir);
        error_guard_pop(&guard);
        error_rethrow();
    }

    src = load_file(path);
    /* lexer_new only scans line starts; it is needed for runtime error
       snippets even when the cache lets us skip the parser. */
    l   = lexer_new((const char *)src);
    g_last_lexer = (Lexer *)l;

    size_t src_len = strlen((const char *)src);
    ast = bxcache_load(path, (const char *)src, src_len);
    if (ast) {
        parsed = 1;
    } else {
        p  = parser_new((Lexer *)l);
        ast = parser_parse((Parser *)p);
        parsed = 1;

        if (p->had_error) {
            ast_free((ASTNode *)ast);
            parser_free((Parser *)p);
            lexer_free((Lexer *)l);
            g_last_lexer = NULL;
            bx_free((void *)src);
            error_guard_pop(&guard);
            exit(1);
        }
        bxcache_save(path, (const char *)src, src_len, (ASTNode *)ast);
    }

    compile_ast((ASTNode *)ast, &chunk);

    if (g_cli_debug)
        chunk_disasm_tree(&chunk, path);

    /* Copy source lines for runtime error reporting */
    line_count = l->line_count;
    source_lines = (char **)bx_calloc((size_t)line_count, sizeof(char *));
    for (int i = 0; i < line_count; i++) {
        source_lines[i] = lexer_get_line((Lexer *)l, i + 1);
    }

    ast_free((ASTNode *)ast); ast = NULL;
    parser_free((Parser *)p); p = NULL;
    lexer_free((Lexer *)l);   l = NULL;
    g_last_lexer = NULL;
    bx_free((void *)src);        src = NULL;

    if (g_cli_check) {
        /* --check: parse + compile only.  Compile-time errors (syntax,
           unknown builtins, wrong arity, const-limit, loop-control misuse)
           have already been reported and exited above; reaching here means
           the file compiles cleanly.  Nothing is executed and imports are
           not loaded. */
        chunk_free(&chunk);
        for (int i = 0; i < line_count; i++)
            if (source_lines[i]) free(source_lines[i]);
        bx_free(source_lines);
        error_guard_pop(&guard);
        printf("%s: ok\n", path);
        return;
    }

    /* Extract script directory for relative imports */
    char *path_copy = bx_strdup(path);
    if (path_copy) {
        script_dir = bx_strdup(dirname(path_copy));
        bx_free(path_copy);
    }

    vm_set_script_args(script_argc, script_argv);
    vm_set_script_dir((const char *)script_dir);
    vm_set_profile(g_cli_profile);
    BloomValue v = vm_run(&chunk, NULL, (char **)source_lines, line_count);
    value_drop(&v);
    if (g_cli_profile) vm_profile_report(stderr);
    chunk_free(&chunk);
    bx_free((void *)script_dir);
    for (int i = 0; i < line_count; i++)
        if (source_lines[i]) free(source_lines[i]);
    bx_free(source_lines);
    error_guard_pop(&guard);
}

/* ─── REPL ──────────────────────────────────────────────────────────────────── */

static int repl_exec(const char *source, Env *env) {
    Lexer   *volatile l = NULL;
    Parser  *volatile p = NULL;
    ASTNode *volatile ast = NULL;
    int      volatile parsed = 0;
    Chunk chunk;
    chunk_init(&chunk);

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        if (parsed) {
            if (ast) ast_free((ASTNode *)ast);
            if (p) parser_free((Parser *)p);
        } else {
            if (p) parser_free((Parser *)p);
        }
        if (l) lexer_free((Lexer *)l);
        g_last_lexer = NULL;
        chunk_free(&chunk);
        error_guard_pop(&guard);
        error_rethrow();
    }

    l   = lexer_new(source);
    g_last_lexer = (Lexer *)l;
    p   = parser_new((Lexer *)l);
    ast = parser_parse((Parser *)p);
    parsed = 1;

    if (p->had_error) {
        ast_free((ASTNode *)ast);
        parser_free((Parser *)p);
        lexer_free((Lexer *)l);
        g_last_lexer = NULL;
        chunk_free(&chunk);
        error_guard_pop(&guard);
        return 1;
    }

    compile_ast_seeded((ASTNode *)ast, &chunk, env);

    if (g_cli_debug)
        chunk_disasm_tree(&chunk, "<eval>");

    ast_free((ASTNode *)ast); ast = NULL;
    parser_free((Parser *)p); p = NULL;
    lexer_free((Lexer *)l);   l = NULL;
    g_last_lexer = NULL;

    BloomValue result = vm_run(&chunk, env, NULL, 0);
    chunk_free(&chunk);

    if (result.type != VAL_NONE) {
        if (result.type == VAL_STR) printf("\"%s\"\n", result.s);
        else { value_print(result); printf("\n"); }
    }
    value_drop(&result);
    error_guard_pop(&guard);
    return 0;
}

/* Read one line from stdin with no fixed length limit.
   Returns a malloc'd string (trailing newline included if present),
   or NULL at EOF / on allocation failure. */
static char *repl_read_line(void) {
    size_t cap = 256, len = 0;
    char *line = (char *)bx_malloc(cap);
    if (!line) return NULL;
    line[0] = '\0';
    while (fgets(line + len, (int)(cap - len), stdin)) {
        len += strlen(line + len);
        if (len > 0 && line[len - 1] == '\n') return line;
        if (feof(stdin) || ferror(stdin)) return line;
        if (cap - len < 2) {
            size_t ncap = cap * 2;
            char *nl = (char *)bx_realloc(line, ncap);
            if (!nl) { bx_free(line); return NULL; }
            line = nl;
            cap = ncap;
        }
    }
    if (len == 0) { bx_free(line); return NULL; }
    return line;
}

/* ─── TTY line editor with history (up/down arrows, editing keys) ────────── */
/* Non-TTY stdin (pipes, tests) keeps the plain repl_read_line() path above. */

#ifndef _WIN32
static char *repl_history_path(void) {
    const char *p = getenv("BLOOMX_HISTORY_FILE");
    if (p && *p) {
        char *r = (char *)bx_malloc(strlen(p) + 1);
        if (r) strcpy(r, p);
        return r;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) return NULL;
    const char *leaf = "/.bloomx_history";
    char *r = (char *)bx_malloc(strlen(home) + strlen(leaf) + 1);
    if (!r) return NULL;
    strcpy(r, home);
    strcat(r, leaf);
    return r;
}

/* UTF-8 aware step back/forward over one character. */
static size_t utf8_prev(const char *s, size_t cur) {
    if (cur == 0) return 0;
    size_t i = cur - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}
static size_t utf8_next(const char *s, size_t len, size_t cur) {
    if (cur >= len) return len;
    size_t i = cur + 1;
    while (i < len && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

typedef struct {
    char  *buf;
    size_t len, cap, cur;
} ReplEdit;

static int edit_reserve(ReplEdit *e, size_t extra) {
    if (e->len + extra + 1 <= e->cap) return 1;
    size_t ncap = e->cap ? e->cap : 128;
    while (ncap < e->len + extra + 1) ncap *= 2;
    char *nb = (char *)bx_realloc(e->buf, ncap);
    if (!nb) return 0;
    e->buf = nb;
    e->cap = ncap;
    return 1;
}
static void edit_set(ReplEdit *e, const char *s) {
    size_t n = s ? strlen(s) : 0;
    if (!edit_reserve(e, n)) return;
    if (n) memcpy(e->buf, s, n);
    e->buf[n] = '\0';
    e->len = e->cur = n;
}
static void edit_insert(ReplEdit *e, const char *s, size_t n) {
    if (!edit_reserve(e, n)) return;
    memmove(e->buf + e->cur + n, e->buf + e->cur, e->len - e->cur + 1);
    memcpy(e->buf + e->cur, s, n);
    e->len += n;
    e->cur += n;
}
static void edit_delete_range(ReplEdit *e, size_t a, size_t b) {
    if (a >= b) return;
    memmove(e->buf + a, e->buf + b, e->len - b + 1);
    e->len -= b - a;
    e->cur = a;
}
static void repl_redraw(const char *prompt, const ReplEdit *e) {
    fputs("\r", stdout);
    fputs(prompt, stdout);
    if (e->len) fwrite(e->buf, 1, e->len, stdout);
    fputs("\x1b[K", stdout);
    if (e->len > e->cur) printf("\x1b[%zuD", e->len - e->cur);
    fflush(stdout);
}

/* Read one line in raw mode with history navigation.  Returns a malloc'd
   line WITHOUT the trailing newline, or NULL at EOF. */
static char *repl_read_line_tty(const char *prompt, ReplHistory *hist,
                                struct termios *orig) {
    ReplEdit e = {0};
    if (!edit_reserve(&e, 0)) return NULL;
    e.buf[0] = '\0';

    int hcount = repl_history_count(hist);
    int hpos = hcount;              /* hcount = editing the draft line */
    char *draft = NULL;

    repl_redraw(prompt, &e);
    for (;;) {
        unsigned char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) {
            /* EOF / error: submit what we have (like the pipe path). */
            bx_free(draft);
            if (e.len == 0) { bx_free(e.buf); return NULL; }
            fputs("\r\n", stdout); fflush(stdout);
            return e.buf;
        }
        if (c == '\r' || c == '\n') {
            fputs("\r\n", stdout); fflush(stdout);
            bx_free(draft);
            return e.buf;
        }
        if (c == 4) {               /* Ctrl-D: EOF on empty line, else delete */
            if (e.len == 0) {
                bx_free(draft); bx_free(e.buf);
                return NULL;
            }
            if (e.cur < e.len) {
                size_t nx = utf8_next(e.buf, e.len, e.cur);
                edit_delete_range(&e, e.cur, nx);
                repl_redraw(prompt, &e);
            }
            continue;
        }
        if (c == 3) {               /* Ctrl-C: cancel the current line */
            e.len = e.cur = 0; e.buf[0] = '\0';
            hpos = hcount;
            fputs("^C\r\n", stdout);
            repl_redraw(prompt, &e);
            continue;
        }
        if (c == 127 || c == 8) {   /* Backspace */
            if (e.cur > 0) {
                size_t pv = utf8_prev(e.buf, e.cur);
                edit_delete_range(&e, pv, e.cur);
                repl_redraw(prompt, &e);
            }
            continue;
        }
        if (c == 1) {               /* Ctrl-A: home */
            e.cur = 0; repl_redraw(prompt, &e); continue;
        }
        if (c == 5) {               /* Ctrl-E: end */
            e.cur = e.len; repl_redraw(prompt, &e); continue;
        }
        if (c == 11) {              /* Ctrl-K: kill to end */
            if (e.cur < e.len) { e.len = e.cur; e.buf[e.len] = '\0'; repl_redraw(prompt, &e); }
            continue;
        }
        if (c == 21) {              /* Ctrl-U: kill to start */
            if (e.cur > 0) { edit_delete_range(&e, 0, e.cur); repl_redraw(prompt, &e); }
            continue;
        }
        if (c == 12) {              /* Ctrl-L: clear screen, redraw */
            fputs("\x1b[2J\x1b[H", stdout); repl_redraw(prompt, &e); continue;
        }
        if (c == 27) {              /* ESC sequence */
            unsigned char s1 = 0, s2 = 0;
            if (read(STDIN_FILENO, &s1, 1) <= 0) continue;
            if (s1 != '[' && s1 != 'O') continue;
            if (read(STDIN_FILENO, &s2, 1) <= 0) continue;
            if (s2 >= '0' && s2 <= '9') {
                unsigned char tilde = 0;
                if (read(STDIN_FILENO, &tilde, 1) <= 0) continue;
                if (s2 == '3' && tilde == '~' && e.cur < e.len) {
                    size_t nx = utf8_next(e.buf, e.len, e.cur);
                    edit_delete_range(&e, e.cur, nx);
                    repl_redraw(prompt, &e);
                }
                continue;
            }
            if (s2 == 'A') {        /* Up: older history entry */
                if (hpos > 0) {
                    if (hpos == hcount) {
                        bx_free(draft);
                        draft = (char *)bx_malloc(e.len + 1);
                        if (draft) memcpy(draft, e.buf, e.len + 1);
                    }
                    hpos--;
                    edit_set(&e, repl_history_get(hist, hpos));
                    repl_redraw(prompt, &e);
                }
            } else if (s2 == 'B') { /* Down: newer entry, then the draft */
                if (hpos < hcount) {
                    hpos++;
                    edit_set(&e, hpos == hcount ? (draft ? draft : "")
                                                : repl_history_get(hist, hpos));
                    repl_redraw(prompt, &e);
                }
            } else if (s2 == 'C') { /* Right */
                if (e.cur < e.len) {
                    e.cur = utf8_next(e.buf, e.len, e.cur);
                    repl_redraw(prompt, &e);
                }
            } else if (s2 == 'D') { /* Left */
                if (e.cur > 0) {
                    e.cur = utf8_prev(e.buf, e.cur);
                    repl_redraw(prompt, &e);
                }
            } else if (s2 == 'H') { /* Home */
                e.cur = 0; repl_redraw(prompt, &e);
            } else if (s2 == 'F') { /* End */
                e.cur = e.len; repl_redraw(prompt, &e);
            }
            continue;
        }
        if (c >= 32) {              /* printable byte (UTF-8 bytes pass through) */
            char ch = (char)c;
            edit_insert(&e, &ch, 1);
            /* A manual edit detaches from the history cursor. */
            if (hpos != hcount) hpos = hcount;
            repl_redraw(prompt, &e);
        }
    }
}
#else
static char *repl_read_line_tty(const char *prompt, ReplHistory *hist, void *orig) {
    (void)prompt; (void)hist; (void)orig;
    return NULL;
}
#endif

/* Append s to a dynamically grown string buffer. Returns 1 on success. */
static int repl_buf_append(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t sl = strlen(s);
    if (*len + sl + 1 > *cap) {
        size_t ncap = *cap ? *cap : 256;
        while (ncap < *len + sl + 1) ncap *= 2;
        char *nb = (char *)bx_realloc(*buf, ncap);
        if (!nb) return 0;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, sl + 1);
    *len += sl;
    return 1;
}

static void run_repl(void) {
    char  *buf = NULL;
    size_t buf_len = 0, buf_cap = 0;

    volatile int pending_header = 0;
    volatile int bracket_depth  = 0;

    Env *env = env_new(NULL);
    env_mark_root(env);

    printf("BloomX " BLOOMX_VERSION "  [bytecode VM]  —  type 'exit' to quit\n\n");
    vm_set_script_args(0, NULL);

#ifndef _WIN32
    int tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
#else
    int tty = 0;
#endif
    ReplHistory *hist = tty ? repl_history_new(500) : NULL;
    char *hist_path = (tty && hist) ? repl_history_path() : NULL;
    if (hist && hist_path) repl_history_load(hist, hist_path);
#ifndef _WIN32
    struct termios orig_term;
    int raw_on = 0;
    if (tty && tcgetattr(STDIN_FILENO, &orig_term) == 0) {
        struct termios raw = orig_term;
        raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_iflag &= ~(tcflag_t)(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) raw_on = 1;
    }
    if (!raw_on) tty = 0;   /* no raw mode: fall back to the pipe reader */
#endif

    while (1) {
        const char *prompt = (pending_header || bracket_depth > 0) ? "...  " : ">>>  ";
        char *line;
        if (tty) {
#ifndef _WIN32
            line = repl_read_line_tty(prompt, hist, &orig_term);
#else
            line = NULL;
#endif
        } else {
            printf("%s", prompt);
            fflush(stdout);
            line = repl_read_line();
            if (line) {
                size_t n = strlen(line);
                if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
            }
        }
        if (!line) { printf("\n"); break; }
        if (tty && hist) repl_history_add(hist, line);

        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';

        /* Hard escape: exit or quit alone on a line always exits */
        if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0 ||
            strcmp(line, "exit()") == 0 || strcmp(line, "quit()") == 0) {
            bx_free(line);
            break;
        }

        if (len == 0 || leading_spaces(line) == (int)len) {
            if ((pending_header || bracket_depth > 0) && buf_len > 0) {
                pending_header = 0;
                bracket_depth  = 0;
                if (setjmp(g_bx_err_jmp) == 0)
                    repl_exec(buf, env);
                g_bx_had_error = 0;
                buf_len = 0;
                if (buf) buf[0] = '\0';
            }
            bx_free(line);
            continue;
        }

        if (ends_with_colon(line)) pending_header = 1;
        bracket_depth += bracket_delta(line);
        if (bracket_depth < 0) bracket_depth = 0;
        if (pending_header && bracket_depth > 0) pending_header = 0;

        if (!repl_buf_append(&buf, &buf_len, &buf_cap, line) ||
            !repl_buf_append(&buf, &buf_len, &buf_cap, "\n")) {
            fprintf(stderr, "bloomx: out of memory\n");
            bx_free(line);
            break;
        }
        bx_free(line);

        if (!pending_header && bracket_depth == 0) {
            if (setjmp(g_bx_err_jmp) == 0)
                repl_exec(buf, env);
            g_bx_had_error = 0;
            buf_len = 0;
            if (buf) buf[0] = '\0';
        }
    }

#ifndef _WIN32
    if (raw_on && tcsetattr(STDIN_FILENO, TCSANOW, &orig_term) != 0) { /* best effort */ }
#endif
    if (hist && hist_path) repl_history_save(hist, hist_path);
    bx_free(hist_path);
    repl_history_free(hist);
    bx_free(buf);
    env_force_free(env);
    printf("Goodbye.\n");
}

/* ─── Eval runner ───────────────────────────────────────────────────────────── */

static void run_eval(const char *source) {
    if (setjmp(g_bx_err_jmp) != 0) {
        if (g_cli_profile) vm_profile_report(stderr);
        env_free_chain(g_bx_current_env);
        g_bx_current_env = NULL;
        exit(1);
    }

    Env *env = env_new(NULL);
    env_mark_root(env);
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        error_guard_pop(&guard);
        env_force_free(env);
        error_rethrow();
    }
    vm_set_script_args(0, NULL);
    vm_set_profile(g_cli_profile);
    (void)repl_exec(source, env);
    if (g_cli_profile) vm_profile_report(stderr);
    error_guard_pop(&guard);
    env_force_free(env);
}

/* ─── Entry point ───────────────────────────────────────────────────────────── */

static void print_usage(FILE *out) {
    fprintf(out,
        "Usage: bloomx [options] [script.bx] [args...]\n"
        "       bloomx -e <expression>\n"
        "\n"
        "Options:\n"
        "  -e, --eval <code>   evaluate code and exit\n"
        "  -h, --help          show this help message and exit\n"
        "      --version       show version information and exit\n"
        "  -d, --debug         dump compiled bytecode (all chunks) to stderr, then run\n"
        "      --check         parse and compile only; report errors, do not run\n"
        "      --profile       print a function/opcode profile report to stderr on exit\n"
        "      --no-cache      do not read or write the compiled-program cache (.bxc)\n"
        "      --status        print version/state status; also publishes the state file\n"
        "      --json          with --status, print one machine-readable JSON line instead\n"
        "\n"
        "Flags may be combined before the script path, e.g.\n"
        "  bloomx --debug --profile script.bx\n"
        "\n"
        "Compiled-program cache: parsed programs are cached in\n"
        "  $BLOOMX_CACHE_DIR, else $XDG_CACHE_HOME/bloomx, else $HOME/.cache/bloomx\n"
        "Set BLOOMX_NO_CACHE=1 or pass --no-cache to disable it.\n"
        "\n"
        "Graphics (SDL shim, examples/06-ffi/gfx_*.bx): software-rendered on the CPU.\n"
        "  One core, no GPU path, no vsync; full detail is about 30 FPS and smaller\n"
        "  windows are faster. See docs/GFX_LIMITS.md.\n"
        "Status file: $BLOOMX_STATE_DIR, else $XDG_STATE_HOME/bloomx, else\n"
        "  $HOME/.local/state/bloomx/status.json (written by --status).\n");
}

int main(int argc, char *argv[]) {
    g_bloomx_stdlib_path = getenv("BLOOMX_STDLIB");

    int argi = 1;
    int eval_mode = 0;
    int status_mode = 0, status_json = 0;
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--debug") == 0 || strcmp(a, "-d") == 0) {
            g_cli_debug = 1;
        } else if (strcmp(a, "--status") == 0) {
            status_mode = 1;
        } else if (strcmp(a, "--json") == 0) {
            status_json = 1;
        } else if (strcmp(a, "--check") == 0) {
            g_cli_check = 1;
        } else if (strcmp(a, "--profile") == 0) {
            g_cli_profile = 1;
        } else if (strcmp(a, "--no-cache") == 0) {
            bxcache_set_enabled(0);
        } else if (strcmp(a, "--version") == 0 || strcmp(a, "-v") == 0) {
            printf("BloomX %s\n", BLOOMX_VERSION);
            return 0;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(a, "-e") == 0 || strcmp(a, "--eval") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Usage: bloomx -e <expression>\n");
                return 1;
            }
            argi++;              /* argv[argi] is the expression */
            eval_mode = 1;
            break;
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "bloomx: unknown option '%s'\nTry 'bloomx --help'.\n", a);
            return 1;
        } else {
            break;               /* script path: everything after it is argv */
        }
    }

    if (status_json && !status_mode) {
        fprintf(stderr, "bloomx: --json only applies to --status\nTry 'bloomx --help'.\n");
        return 1;
    }
    if (status_mode) {
        if (argi < argc) {
            fprintf(stderr, "bloomx: --status does not take a script or arguments\nTry 'bloomx --help'.\n");
            return 1;
        }
        return bloomx_status_command(status_json);
    }

    if (eval_mode) {
        if (g_cli_check) {
            fprintf(stderr, "bloomx: --check does not apply to -e (use a script file)\n");
            return 1;
        }
        run_eval(argv[argi]);
        return 0;
    }

    if (argi >= argc) {
        if (g_cli_debug || g_cli_check || g_cli_profile) {
            fprintf(stderr, "bloomx: --debug, --check and --profile need a script file\nTry 'bloomx --help'.\n");
            return 1;
        }
        run_repl();
        return 0;
    }

    run_file(argv[argi], argc - argi - 1, argv + argi + 1);
    return 0;
}
