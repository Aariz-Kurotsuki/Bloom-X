/*
 * bloomx/lsp.c — BloomX language server (Language Server Protocol over stdio).
 *
 * A small editor-independent companion to the interpreter.  It speaks
 * JSON-RPC 2.0 with Content-Length framing on stdin/stdout and implements
 * the "LSP basics":
 *
 *   initialize / initialized / shutdown / exit
 *   textDocument/didOpen, didChange, didSave, didClose
 *       -> textDocument/publishDiagnostics (compile errors from the real
 *          lexer/parser/compiler, nothing is executed)
 *   textDocument/hover
 *       -> documentation for keywords and builtins, or the declaring line of
 *          a function / variable in the current document
 *   textDocument/completion
 *       -> keywords, builtins, and identifiers found in the document
 *
 * Diagnostics reuse the interpreter's compiler in-process: the source is
 * parsed and compiled with error printing suppressed, and the error guard
 * catches the first error (code, line, column, message).  Nothing from the
 * compiler reaches stdout, so the protocol stream stays clean.
 *
 * Build: make (produces ./bloomx-lsp next to ./bloomx).
 */

#include <ctype.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "error.h"
#include "lexer.h"
#include "parser.h"
#include "value.h"
#include "vm.h"
#include "json.h"
#include "version.h"

/* ── Small string builder ────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} SB;

static void sb_init(SB *b) {
    b->cap = 256;
    b->len = 0;
    b->buf = (char *)malloc(b->cap);
    if (!b->buf) exit(1);
    b->buf[0] = '\0';
}

static void sb_free(SB *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

static void sb_reserve(SB *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra + 1) nc *= 2;
    char *nb = (char *)realloc(b->buf, nc);
    if (!nb) exit(1);
    b->buf = nb;
    b->cap = nc;
}

static void sb_putn(SB *b, const char *s, size_t n) {
    sb_reserve(b, n);
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void sb_puts(SB *b, const char *s) { sb_putn(b, s, strlen(s)); }

static void sb_putc(SB *b, char c) { sb_putn(b, &c, 1); }

static void sb_printf(SB *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        sb_reserve(b, (size_t)n);
        vsnprintf(b->buf + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

/* Append s as a JSON string literal (quoted + escaped). NULL -> "". */
static void sb_json_str(SB *b, const char *s) {
    if (!s) s = "";
    sb_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"':  sb_puts(b, "\\\""); break;
            case '\\': sb_puts(b, "\\\\"); break;
            case '\n': sb_puts(b, "\\n");  break;
            case '\r': sb_puts(b, "\\r");  break;
            case '\t': sb_puts(b, "\\t");  break;
            default:
                if (c < 0x20) sb_printf(b, "\\u%04x", (unsigned)c);
                else sb_putc(b, (char)c);
        }
    }
    sb_putc(b, '"');
}

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ── JSON helpers on BloomValue maps (from bx_json_parse) ────────────────── */

static char *jget_str_dup(BloomValue *obj, const char *key) {
    if (!obj || obj->type != VAL_MAP) return NULL;
    BloomValue v = map_get(obj, key);
    char *r = (v.type == VAL_STR) ? xstrdup(v.s) : NULL;
    value_drop(&v);
    return r;
}

static int jget_int(BloomValue *obj, const char *key, long long *out) {
    if (!obj || obj->type != VAL_MAP) return 0;
    BloomValue v = map_get(obj, key);
    int ok = 0;
    if (v.type == VAL_INT) { *out = v.i; ok = 1; }
    else if (v.type == VAL_FLOAT) { *out = (long long)v.f; ok = 1; }
    value_drop(&v);
    return ok;
}

/* ── Protocol I/O ────────────────────────────────────────────────────────── */

/* Returns 1 = message in *out_body, 0 = EOF, 2 = malformed header (skip). */
static int read_message(char **out_body, size_t *out_len) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t n = 0;
    long clen = -1;

    while ((n = getline(&line, &cap, stdin)) > 0) {
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) break;
        if (strncmp(line, "Content-Length:", 15) == 0)
            clen = strtol(line + 15, NULL, 10);
    }
    free(line);
    if (n < 0) return 0;
    if (clen < 0) return 2;
    if (clen > 64 * 1024 * 1024) return 0;

    char *body = (char *)malloc((size_t)clen + 1);
    if (!body) return 0;
    size_t got = fread(body, 1, (size_t)clen, stdin);
    body[got] = '\0';
    if (got != (size_t)clen) { free(body); return 0; }
    *out_body = body;
    *out_len = got;
    return 1;
}

static void write_message(const char *body, size_t len) {
    printf("Content-Length: %zu\r\n\r\n", len);
    fwrite(body, 1, len, stdout);
    fflush(stdout);
}

static void append_id(SB *b, BloomValue *idv) {
    if (idv->type == VAL_INT)       sb_printf(b, "%lld", idv->i);
    else if (idv->type == VAL_STR)  sb_json_str(b, idv->s);
    else                            sb_puts(b, "null");
}

/* result_json == NULL sends "result":null. */
static void send_result(BloomValue *idv, const char *result_json) {
    SB b;
    sb_init(&b);
    sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    append_id(&b, idv);
    sb_puts(&b, ",\"result\":");
    sb_puts(&b, result_json ? result_json : "null");
    sb_putc(&b, '}');
    write_message(b.buf, b.len);
    sb_free(&b);
}

static void send_error(BloomValue *idv, int code, const char *msg) {
    SB b;
    sb_init(&b);
    sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    append_id(&b, idv);
    sb_printf(&b, ",\"error\":{\"code\":%d,\"message\":", code);
    sb_json_str(&b, msg);
    sb_puts(&b, "}}");
    write_message(b.buf, b.len);
    sb_free(&b);
}

/* ── Document store ──────────────────────────────────────────────────────── */

typedef struct {
    char *uri;
    char *text;
} Doc;

static Doc *g_docs = NULL;
static int  g_doc_count = 0;
static int  g_doc_cap = 0;

static Doc *doc_find(const char *uri) {
    if (!uri) return NULL;
    for (int i = 0; i < g_doc_count; i++)
        if (strcmp(g_docs[i].uri, uri) == 0) return &g_docs[i];
    return NULL;
}

static Doc *doc_set(const char *uri, const char *text) {
    Doc *d = doc_find(uri);
    if (d) {
        char *nt = xstrdup(text);
        if (!nt) return NULL;
        free(d->text);
        d->text = nt;
        return d;
    }
    if (g_doc_count >= g_doc_cap) {
        int nc = g_doc_cap ? g_doc_cap * 2 : 8;
        Doc *nd = (Doc *)realloc(g_docs, (size_t)nc * sizeof(Doc));
        if (!nd) return NULL;
        g_docs = nd;
        g_doc_cap = nc;
    }
    char *u = xstrdup(uri);
    char *t = xstrdup(text);
    if (!u || !t) { free(u); free(t); return NULL; }
    d = &g_docs[g_doc_count++];
    d->uri = u;
    d->text = t;
    return d;
}

static void doc_remove(const char *uri) {
    for (int i = 0; i < g_doc_count; i++) {
        if (strcmp(g_docs[i].uri, uri) == 0) {
            free(g_docs[i].uri);
            free(g_docs[i].text);
            g_docs[i] = g_docs[g_doc_count - 1];
            g_doc_count--;
            return;
        }
    }
}

static void docs_free(void) {
    for (int i = 0; i < g_doc_count; i++) {
        free(g_docs[i].uri);
        free(g_docs[i].text);
    }
    free(g_docs);
    g_docs = NULL;
    g_doc_count = g_doc_cap = 0;
}

/* ── Compile-only check (diagnostics) ────────────────────────────────────── */

typedef struct {
    int  ok;
    int  line;
    int  col;
    char code[16];
    char msg[512];
} CheckResult;

/* Parse + compile `text` without executing anything.  Compiler errors are
   caught through the normal error guard with printing suppressed. */
static void check_source(const char *text, CheckResult *res) {
    memset(res, 0, sizeof(*res));
    res->ok = 1;

    Lexer *volatile l = NULL;
    Parser *volatile p = NULL;
    ASTNode *volatile ast = NULL;
    int volatile parsed = 0;
    Chunk chunk;
    chunk_init(&chunk);

    int prev_suppress = g_bx_error_print_suppress;
    g_bx_error_print_suppress = prev_suppress + 1;

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        res->ok = 0;
        res->line = g_bx_last_error_line;
        res->col  = g_bx_last_error_col;
        snprintf(res->code, sizeof(res->code), "%s", g_bx_last_error_code);
        snprintf(res->msg, sizeof(res->msg), "%s", g_bx_last_error);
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
        g_bx_error_print_suppress = prev_suppress;
        return;
    }

    l = lexer_new(text);
    g_last_lexer = l;
    p = parser_new(l);
    ast = parser_parse(p);
    parsed = 1;

    if (p->had_error) {
        res->ok = 0;
        res->line = g_bx_last_error_line;
        res->col  = g_bx_last_error_col;
        snprintf(res->code, sizeof(res->code), "%s", g_bx_last_error_code);
        snprintf(res->msg, sizeof(res->msg), "%s",
                 g_bx_last_error[0] ? g_bx_last_error : "parse error");
    } else {
        compile_ast((ASTNode *)ast, &chunk);
    }

    ast_free((ASTNode *)ast);
    parser_free((Parser *)p);
    lexer_free((Lexer *)l);
    g_last_lexer = NULL;
    chunk_free(&chunk);
    error_guard_pop(&guard);
    g_bx_error_print_suppress = prev_suppress;
}

static void publish_diagnostics_uri(const char *uri, const Doc *d) {
    CheckResult r;
    if (d) {
        check_source(d->text, &r);
    } else {
        memset(&r, 0, sizeof(r));
        r.ok = 1;
    }

    SB b;
    sb_init(&b);
    sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    sb_json_str(&b, uri);
    sb_puts(&b, ",\"diagnostics\":[");
    if (!r.ok) {
        int line = r.line > 0 ? r.line - 1 : 0;
        int col  = r.col  > 0 ? r.col  - 1 : 0;
        sb_printf(&b,
            "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
            "\"end\":{\"line\":%d,\"character\":%d}},"
            "\"severity\":1,\"code\":",
            line, col, line, col + 1);
        sb_json_str(&b, r.code);
        sb_puts(&b, ",\"source\":\"bloomx\",\"message\":");
        sb_json_str(&b, r.msg);
        sb_putc(&b, '}');
    }
    sb_puts(&b, "]}}");
    write_message(b.buf, b.len);
    sb_free(&b);
}

static void publish_diagnostics(Doc *d) {
    if (d) publish_diagnostics_uri(d->uri, d);
}

/* ── Documentation table (hover + completion) ────────────────────────────── */

typedef struct {
    const char *name;
    const char *doc;   /* markdown for hover */
} DocEntry;

static const DocEntry k_keyword_docs[] = {
    { "func", "**func** — define a function.\n\n```bloomx\nfunc add(a: int, b: int) -> int: [\n    <~ a + b\n]\n```" },
    { "resonate", "**resonate** — load and execute another `.bx` file into the current scope.\n\n```bloomx\nresonate \"stdlib/math.bx\"                  // into current scope\nresonate \"stdlib/math.bx\" as math          // as a namespace object\nresonate softmax, dot from \"stdlib/math.bx\" // selected names only\n```" },
    { "foreign", "**foreign** — declare C functions from a shared library (FFI Stage 1).\n\n```bloomx\nforeign \"libm.so\": [\n    func cos(x: float64) -> float64\n    func pow(x: float64, y: float64) -> float64\n]\n```\n\nAllowed at top level of a script or resonated bridge module (not inside functions/blocks, eval() or the REPL). Copy-in / copy-out argument types: `int32`, `int64`, `float32`, `float64`, `bool`, `str`, `handle`. Return types: the same plus `str` (copied out, NULL -> none), `handle` (opaque `void *`, NULL -> none) and `none` (C void). Parameter modifiers (Gate 3a): `w: out int32` takes a C `int *` and is called with `&variable` (private zeroed scratch cell, value copied back after the call); `win: handle consumes` retires the handle after the call so any later use is a catchable error. `handle` is never dereferenced or printed as an address; a destroyed handle only raises an error when the destroy function is declared `consumes`. `ffi.errno()` returns the C errno left by the last foreign call." },
    { "from", "**from** — selective `resonate`: import only the named functions.\n\n```bloomx\nresonate softmax, dot from \"stdlib/math.bx\"\n```" },
    { "as", "**as** — namespace alias for `resonate`.\n\n```bloomx\nresonate \"stdlib/math.bx\" as math\nwrite(math.dot(a, b))\n```" },
    { "cycle", "**cycle** — loop keyword.\n\n```bloomx\ncycle 10: [ ... ]                 // repeat n times\ncycle while cond: [ ... ]         // while loop\ncycle each item in items: [ ... ]  // list, string or map keys\ncycle each i, item in items: [ ... ] // index, item\ncycle each key, val in m: [ ... ] // map key, value\ncycle each @throttle item in items: [ ... ] // yield 1 ms per iteration\n```" },
    { "each", "**each** — iterate a collection in a `cycle` loop.\n\n```bloomx\ncycle each item in items: [ ... ]        // list, string or map keys\ncycle each i, item in items: [ ... ]     // index, item\ncycle each key, val in m: [ ... ]        // map key, value\ncycle each ch in \"text\": [ ... ]        // characters\n```" },
    { "letx", "**letx** — declare a new variable in the current scope (must come before use).\n\n```bloomx\nletx x: 10\nletx name: \"BloomX\"\nxs[0] = 99                 // list index assign\nm[\"k\"] = 1                // map key assign\n```\n\n`letx` always creates a binding in the current scope and shadows an outer name; plain `=` updates an existing binding." },
    { "switch", "**switch / case** — multi-way branch compared with `==`, no fallthrough.\n\n```bloomx\nswitch value: [\n    case 1: [ write(\"one\") ]\n    case \"a\": [ write(\"letter a\") ]\n    else: [ write(\"other\") ]\n]\n```" },
    { "case", "**case** — a branch of `switch`: `case value: [ ... ]`. Compared with the subject using `==`, first match wins." },
    { "pulse", "**pulse** — run a block immediately as an anonymous function.\n\n```bloomx\npulse: [ ... <~ value ]\n```" },
    { "in", "**in** — binds the loop variable in `cycle each`, or tests membership (`\"key\" in map`)." },
    { "while", "**while** — condition loop: `cycle while cond: [ ... ]`." },
    { "if", "**if** — conditional block.\n\n```bloomx\nif x |> 10: [ ... ]\nelif x == 10: [ ... ]\nelse: [ ... ]\n```" },
    { "elif", "**elif** — else-if branch." },
    { "else", "**else** — fallback branch of `if` or `try`." },
    { "break", "**break** — leave the innermost loop." },
    { "continue", "**continue** — skip to the next loop iteration." },
    { "try", "**try / catch** — catch runtime errors.\n\n```bloomx\ntry: [ ... ] catch err: [ write(err) ]\n```" },
    { "catch", "**catch** — binds the error message raised in the preceding `try` block." },
    { "probe", "**probe** — development helper. `probe x` prints the value and type of `x`; `probe *` dumps the current scope." },
    { "and", "**and** — logical AND." },
    { "or", "**or** — logical OR." },
    { "not", "**not** — logical NOT." },
    { "true", "**true** — boolean true." },
    { "false", "**false** — boolean false." },
    { "none", "**none** — the absence of a value." },
    { "??", "**??** — nullish coalescing: returns the left side unless it is `none`.\n\n`val = map.get(m, \"x\") ?? \"default\"`" },
    { "@throttle", "**@throttle** — loop hint: briefly yields inside tight loops to avoid hogging the CPU." },
};

static const DocEntry k_builtin_docs[] = {
    { "write", "**write(...values)** — print values to stdout, separated by spaces, ending with a newline." },
    { "read", "**read()** — read one line from stdin." },
    { "len", "**len(x)** — length of a string, list or map." },
    { "type", "**type(x)** — name of a value's type as a string (`\"int\"`, `\"str\"`, `\"list\"`, ...)." },
    { "push", "**push(list, value)** — append `value` to the list variable (same as `list.push`)." },
    { "assert", "**assert(cond, msg)** — raise a runtime error when `cond` is falsy." },
    { "swap", "**swap(a, b)** — swap the values of two variables." },
    { "eval", "**eval(source)** — parse and run BloomX source in the current scope." },
    { "help", "**help(topic)** — show built-in help: `help()`, `help(\"str\")`, `help(my_func)`." },
    { "exit", "**exit([code])** — terminate immediately, optionally with an exit code." },
    { "time", "**time()** — current wall-clock time in seconds (same as `io.time()`)." },

    { "ffi.errno", "**ffi.errno()** — C `errno` value left by the last foreign call (int; 0 when none was set)." },

    { "num.int", "**num.int(x)** — convert to integer." },
    { "num.float", "**num.float(x)** — convert to float." },
    { "num.abs", "**num.abs(x)** — absolute value." },
    { "num.sqrt", "**num.sqrt(x)** — square root." },
    { "num.pow", "**num.pow(x, y)** — x to the power of y." },
    { "num.floor", "**num.floor(x)** — round down." },
    { "num.ceil", "**num.ceil(x)** — round up." },
    { "num.round", "**num.round(x)** — round to the nearest integer." },
    { "num.rand", "**num.rand()** — random float between 0.0 and 1.0." },
    { "num.log", "**num.log(x)** — natural logarithm." },
    { "num.exp", "**num.exp(x)** — e raised to x." },
    { "num.sigmoid", "**num.sigmoid(x)** — logistic sigmoid." },
    { "num.tanh", "**num.tanh(x)** — hyperbolic tangent." },
    { "num.relu", "**num.relu(x)** — max(0, x)." },

    { "str.len", "**str.len(s)** — length of the string in characters (UTF-8 code points)." },
    { "str.bytes", "**str.bytes(s)** — length of the string in bytes." },
    { "str.upper", "**str.upper(s)** — convert to uppercase." },
    { "str.lower", "**str.lower(s)** — convert to lowercase." },
    { "str.char", "**str.char(s, i)** — character (UTF-8 code point) at index i; negative counts from the end." },
    { "str.from", "**str.from(x)** — convert any value to a string." },
    { "str.split", "**str.split(s, sep)** — split the string into a list." },
    { "str.has", "**str.has(s, sub)** — true if s contains sub." },
    { "str.trim", "**str.trim(s)** — remove leading and trailing whitespace." },
    { "str.replace", "**str.replace(s, old, new)** — replace all occurrences of old with new." },
    { "str.starts_with", "**str.starts_with(s, prefix)** — true if s starts with prefix." },
    { "str.ends_with", "**str.ends_with(s, suffix)** — true if s ends with suffix." },
    { "str.index", "**str.index(s, sub)** — character index of sub in s, or -1 if not found." },
    { "str.join", "**str.join(list, sep)** — join a list into a string with a separator." },
    { "str.repeat", "**str.repeat(s, n)** — repeat the string n times." },

    { "list.len", "**list.len(lst)** — number of items." },
    { "list.push", "**list.push(lst, x)** — append x to the list." },
    { "list.pop", "**list.pop(lst)** — remove and return the last item." },
    { "list.first", "**list.first(lst)** — first item (no removal)." },
    { "list.last", "**list.last(lst)** — last item (no removal)." },
    { "list.sort", "**list.sort(lst)** — sort the list in place (numbers, then strings)." },
    { "list.slice", "**list.slice(lst, start, end)** — sublist from index start to end (exclusive)." },
    { "list.merge", "**list.merge(a, b)** — new list combining a and b." },
    { "list.at", "**list.at(lst, i)** — item at index i, or `none` when i is out of range." },
    { "list.type", "**list.type(lst)** — `\"empty\"`, the shared item type name (`int`, `float`, `str`, ...), or `\"mixed\"`." },
    { "list.typed", "**list.typed(lst, type)** — error unless every item has the given type; returns the list. Type is `any`, `int`, `float`, `str`, `bool`, `none`, `list`, `map`, `func`, `mixed`." },

    { "map.get", "**map.get(m, key)** — value for key, or `none` when missing." },
    { "map.has", "**map.has(m, key)** — true if the key exists." },
    { "map.del", "**map.del(m, key)** — delete a key in place." },
    { "map.keys", "**map.keys(m)** — list of all keys (insertion order)." },
    { "map.vals", "**map.vals(m)** — list of all values (insertion order)." },
    { "map.len", "**map.len(m)** — number of entries." },
    { "map.merge", "**map.merge(a, b)** — new map with all of a, then b (b wins on conflict)." },

    { "io.time", "**io.time()** — current wall-clock time in seconds since the Unix epoch." },
    { "io.read_file", "**io.read_file(path)** — read a file as a string." },
    { "io.write_file", "**io.write_file(path, text)** — write text to a file." },
    { "io.append_file", "**io.append_file(path, text)** — append text to a file." },
    { "io.exists", "**io.exists(path)** — true if the file exists." },
    { "io.delete_file", "**io.delete_file(path)** — delete a file; true on success." },

    { "sys.mem_free", "**sys.mem_free()** — free RAM in MB." },
    { "sys.sleep", "**sys.sleep(ms)** — sleep for the given number of milliseconds." },
    { "sys.cpu_count", "**sys.cpu_count()** — number of logical CPU cores." },
    { "sys.time_ms", "**sys.time_ms()** — monotonic time in milliseconds." },
    { "sys.args", "**sys.args()** — command-line arguments passed to the script as a list." },

    { "json.parse", "**json.parse(text [, strict])** — parse one JSON document into a value. With `strict = true`, duplicate keys raise an error." },
    { "json.stringify", "**json.stringify(value)** — serialize a value as compact JSON." },

    { "net.tcp", "**net.tcp()** — create a TCP socket." },
    { "net.bind", "**net.bind(host, port)** — bind a listening socket (port 0 picks a free port)." },
    { "net.listen", "**net.listen(sock, backlog)** — start listening." },
    { "net.accept", "**net.accept(sock)** — accept one connection." },
    { "net.connect", "**net.connect(host, port)** — connect to a TCP server." },
    { "net.send", "**net.send(sock, data)** — queue data for sending." },
    { "net.recv", "**net.recv(sock [, max])** — receive data (\"\" on timeout, `none` on EOF)." },
    { "net.close", "**net.close(sock)** — close a socket." },
    { "net.flush", "**net.flush(sock)** — flush queued data." },
    { "net.settimeout", "**net.settimeout(sock, seconds)** — set the socket timeout (0 = don't wait)." },
    { "net.local_port", "**net.local_port(sock)** — port the socket is bound to." },
};

static const char *k_completion_keywords[] = {
    "func", "cycle", "while", "each", "in", "if", "elif", "else",
    "letx", "switch", "case", "pulse",
    "resonate", "foreign", "from", "as", "try", "catch", "break", "continue",
    "probe", "true", "false", "none", "and", "or", "not", "@throttle",
};

static const char *doc_lookup(const char *name) {
    if (!name || !name[0]) return NULL;
    for (size_t i = 0; i < sizeof(k_keyword_docs) / sizeof(k_keyword_docs[0]); i++)
        if (strcmp(k_keyword_docs[i].name, name) == 0) return k_keyword_docs[i].doc;
    for (size_t i = 0; i < sizeof(k_builtin_docs) / sizeof(k_builtin_docs[0]); i++)
        if (strcmp(k_builtin_docs[i].name, name) == 0) return k_builtin_docs[i].doc;
    return NULL;
}

static int is_doc_keyword(const char *name) {
    for (size_t i = 0; i < sizeof(k_completion_keywords) / sizeof(k_completion_keywords[0]); i++)
        if (strcmp(k_completion_keywords[i], name) == 0) return 1;
    return 0;
}

static int is_doc_builtin(const char *name) {
    for (size_t i = 0; i < sizeof(k_builtin_docs) / sizeof(k_builtin_docs[0]); i++)
        if (strcmp(k_builtin_docs[i].name, name) == 0) return 1;
    return 0;
}

/* ── Hover helpers ───────────────────────────────────────────────────────── */

static int is_ident_char(int c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* Locate a 0-based line inside text.  *start points into text, *len excludes
   the newline (and a trailing '\r'). */
static int doc_line(const char *text, int line, const char **start, size_t *len) {
    int cur = 0;
    const char *p = text;
    while (*p && cur < line) {
        if (*p == '\n') cur++;
        p++;
    }
    if (cur != line) return 0;
    *start = p;
    const char *e = p;
    while (*e && *e != '\n') e++;
    size_t n = (size_t)(e - p);
    if (n > 0 && p[n - 1] == '\r') n--;
    *len = n;
    return 1;
}

/* Does [t, tlen) begin with "func" + spaces + name (function declaration)? */
static int line_declares_func(const char *t, size_t tlen, const char *name) {
    size_t nlen = strlen(name);
    if (tlen < 4 + nlen || strncmp(t, "func", 4) != 0) return 0;
    if (t[4] != ' ' && t[4] != '\t') return 0;
    size_t i = 4;
    while (i < tlen && (t[i] == ' ' || t[i] == '\t')) i++;
    if (i + nlen > tlen || strncmp(t + i, name, nlen) != 0) return 0;
    size_t after = i + nlen;
    if (after < tlen && t[after] != '(' && t[after] != ' ' && t[after] != '\t') return 0;
    return 1;
}

/* Variable declaration: `name = ...` (not `==`), or `letx name: ...`. */
static int line_declares_var(const char *t, size_t tlen, const char *name) {
    size_t nlen = strlen(name);
    if (tlen >= 5 && strncmp(t, "letx", 4) == 0 && (t[4] == ' ' || t[4] == '\t')) {
        size_t i = 4;
        while (i < tlen && (t[i] == ' ' || t[i] == '\t')) i++;
        if (i + nlen <= tlen && strncmp(t + i, name, nlen) == 0) {
            size_t j = i + nlen;
            while (j < tlen && (t[j] == ' ' || t[j] == '\t')) j++;
            if (j < tlen && t[j] == ':') return 1;
        }
        return 0;
    }
    if (tlen < nlen || strncmp(t, name, nlen) != 0) return 0;
    size_t j = nlen;
    while (j < tlen && (t[j] == ' ' || t[j] == '\t')) j++;
    if (j >= tlen || t[j] != '=') return 0;
    if (j + 1 < tlen && t[j + 1] == '=') return 0;   /* comparison, not assignment */
    return 1;
}

/* Find and return (malloc'd) the first trimmed line declaring `name`.
   want_func = 1: function declaration, 0: variable declaration. */
static char *find_decl_line(const char *text, const char *name, int want_func) {
    const char *p = text;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        const char *t = p;
        const char *te = e;
        if (te > t && te[-1] == '\r') te--;
        while (t < te && (*t == ' ' || *t == '\t')) t++;
        size_t tlen = (size_t)(te - t);
        int hit = want_func ? line_declares_func(t, tlen, name)
                            : line_declares_var(t, tlen, name);
        if (hit) {
            if (tlen > 200) tlen = 200;
            char *out = (char *)malloc(tlen + 1);
            if (!out) return NULL;
            memcpy(out, t, tlen);
            out[tlen] = '\0';
            return out;
        }
        p = *e ? e + 1 : e;
    }
    return NULL;
}

static int get_position_params(BloomValue *params, char **uri, int *line, int *ch) {
    BloomValue td  = map_get(params, "textDocument");
    BloomValue pos = map_get(params, "position");
    *uri = jget_str_dup(&td, "uri");
    long long l = 0, c = 0;
    if (!jget_int(&pos, "line", &l)) l = 0;
    if (!jget_int(&pos, "character", &c)) c = 0;
    if (l < 0) l = 0;
    if (c < 0) c = 0;
    if (l > 100000000) l = 100000000;
    if (c > 100000000) c = 100000000;
    *line = (int)l;
    *ch = (int)c;
    value_drop(&pos);
    value_drop(&td);
    return *uri != NULL;
}

static void handle_hover(BloomValue *idv, BloomValue *params) {
    char *uri = NULL;
    int line = 0, ch = 0;
    if (!get_position_params(params, &uri, &line, &ch)) {
        free(uri);
        send_result(idv, NULL);
        return;
    }
    Doc *d = doc_find(uri);
    free(uri);
    if (!d) { send_result(idv, NULL); return; }

    const char *ls = NULL;
    size_t llen = 0;
    if (!doc_line(d->text, line, &ls, &llen) || llen == 0) {
        send_result(idv, NULL);
        return;
    }
    if (ch >= (int)llen) ch = (int)llen - 1;
    if (!is_ident_char(ls[ch])) {
        if (ch > 0 && is_ident_char(ls[ch - 1])) ch--;
        else { send_result(idv, NULL); return; }
    }

    int s = ch, e = ch + 1;
    while (s > 0 && is_ident_char(ls[s - 1])) s--;
    while (e < (int)llen && is_ident_char(ls[e])) e++;

    /* Qualified name: include a dotted prefix when present (str.upper, ...). */
    int q = s;
    while (q > 0 && ls[q - 1] == '.') {
        int qs = q - 1;
        while (qs > 0 && is_ident_char(ls[qs - 1])) qs--;
        if (qs == q - 1) break;           /* ".." or leading dot */
        q = qs;
    }

    char name[256], word[256];
    int nlen = e - q;
    if (nlen >= (int)sizeof(name)) nlen = (int)sizeof(name) - 1;
    memcpy(name, ls + q, (size_t)nlen);
    name[nlen] = '\0';
    int wlen = e - s;
    if (wlen >= (int)sizeof(word)) wlen = (int)sizeof(word) - 1;
    memcpy(word, ls + s, (size_t)wlen);
    word[wlen] = '\0';

    const char *doc = doc_lookup(name);
    if (!doc) doc = doc_lookup(word);

    char *decl = NULL;
    if (!doc) {
        decl = find_decl_line(d->text, word, 1);       /* function declaration */
        if (!decl) decl = find_decl_line(d->text, word, 0); /* variable binding */
    }
    if (!doc && !decl) { send_result(idv, NULL); return; }

    SB val, body;
    sb_init(&val);
    sb_init(&body);
    if (doc) {
        sb_puts(&val, doc);
    } else {
        sb_puts(&val, "```bloomx\n");
        sb_puts(&val, decl);
        sb_puts(&val, "\n```");
    }
    sb_puts(&body, "{\"contents\":{\"kind\":\"markdown\",\"value\":");
    sb_json_str(&body, val.buf);
    sb_printf(&body,
        "},\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
        "\"end\":{\"line\":%d,\"character\":%d}}}",
        line, q, line, e);
    send_result(idv, body.buf);
    sb_free(&body);
    sb_free(&val);
    free(decl);
}

/* ── Completion ──────────────────────────────────────────────────────────── */

#define MAX_COMPLETION_DOC_IDENTS 400

static void handle_completion(BloomValue *idv, BloomValue *params) {
    char *uri = NULL;
    int line = 0, ch = 0;
    (void)line;
    (void)ch;
    get_position_params(params, &uri, &line, &ch);
    Doc *d = uri ? doc_find(uri) : NULL;
    free(uri);

    SB b;
    sb_init(&b);
    sb_puts(&b, "{\"isIncomplete\":false,\"items\":[");
    int first = 1;

#define COMP_ITEM(label, kind_, detail) do {                                   \
        if (!first) sb_putc(&b, ',');                                          \
        first = 0;                                                             \
        sb_puts(&b, "{\"label\":");                                            \
        sb_json_str(&b, (label));                                              \
        sb_printf(&b, ",\"kind\":%d,\"detail\":", (kind_));                    \
        sb_json_str(&b, (detail));                                             \
        sb_putc(&b, '}');                                                      \
    } while (0)

    for (size_t i = 0; i < sizeof(k_completion_keywords) / sizeof(k_completion_keywords[0]); i++)
        COMP_ITEM(k_completion_keywords[i], 14, "keyword");
    for (size_t i = 0; i < sizeof(k_builtin_docs) / sizeof(k_builtin_docs[0]); i++)
        COMP_ITEM(k_builtin_docs[i].name, 3, "builtin");

    if (d && d->text && d->text[0]) {
        char *seen[MAX_COMPLETION_DOC_IDENTS];
        int nseen = 0;
        const char *p = d->text;
        while (*p && nseen < MAX_COMPLETION_DOC_IDENTS) {
            if (!(isalpha((unsigned char)*p) || *p == '_')) { p++; continue; }
            const char *s = p;
            p++;
            while (*p && is_ident_char(*p)) p++;
            size_t len = (size_t)(p - s);
            if (len >= 64) continue;                 /* unlikely identifier */
            char ident[64];
            memcpy(ident, s, len);
            ident[len] = '\0';
            if (is_doc_keyword(ident) || is_doc_builtin(ident)) continue;
            int dup = 0;
            for (int i = 0; i < nseen; i++)
                if (strcmp(seen[i], ident) == 0) { dup = 1; break; }
            if (dup) continue;
            seen[nseen] = xstrdup(ident);
            if (!seen[nseen]) break;
            nseen++;
            const char *after = p;
            while (*after == ' ' || *after == '\t') after++;
            int is_fn = (*after == '(');
            COMP_ITEM(ident, is_fn ? 3 : 6, "document");
        }
        for (int i = 0; i < nseen; i++) free(seen[i]);
    }
#undef COMP_ITEM

    sb_puts(&b, "]}");
    send_result(idv, b.buf);
    sb_free(&b);
}

/* ── Message dispatch ────────────────────────────────────────────────────── */

static int g_shutdown_requested = 0;
static int g_exit_requested = 0;

static void handle_message(const char *body, size_t len) {
    BloomValue msg;
    char errbuf[200];
    if (!bx_json_parse(body, len, 0, &msg, errbuf, sizeof(errbuf), NULL))
        return;
    if (msg.type != VAL_MAP) {
        value_drop(&msg);
        return;
    }

    BloomValue methodv = map_get(&msg, "method");
    BloomValue idv     = map_get(&msg, "id");
    BloomValue paramsv = map_get(&msg, "params");

    if (methodv.type != VAL_STR) {          /* a response from the client: ignore */
        value_drop(&paramsv);
        value_drop(&idv);
        value_drop(&methodv);
        value_drop(&msg);
        return;
    }

    const char *method = methodv.s;
    int has_id = (idv.type == VAL_INT || idv.type == VAL_STR);

    if (strcmp(method, "initialize") == 0) {
        SB r;
        sb_init(&r);
        sb_printf(&r,
            "{\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true,"
            "\"completionProvider\":{\"triggerCharacters\":[\".\"]}},"
            "\"serverInfo\":{\"name\":\"bloomx-lsp\",\"version\":\"%s\"}}",
            BLOOMX_VERSION);
        if (has_id) send_result(&idv, r.buf);
        sb_free(&r);
    } else if (strcmp(method, "initialized") == 0 ||
               strcmp(method, "$/cancelRequest") == 0 ||
               strcmp(method, "$/setTrace") == 0) {
        /* notifications: nothing to do */
    } else if (strcmp(method, "shutdown") == 0) {
        g_shutdown_requested = 1;
        if (has_id) send_result(&idv, NULL);
    } else if (strcmp(method, "exit") == 0) {
        g_exit_requested = 1;
    } else if (strcmp(method, "textDocument/didOpen") == 0) {
        BloomValue td = map_get(&paramsv, "textDocument");
        char *uri  = jget_str_dup(&td, "uri");
        char *text = jget_str_dup(&td, "text");
        if (uri && text) {
            Doc *d = doc_set(uri, text);
            if (d) publish_diagnostics(d);
        }
        free(uri);
        free(text);
        value_drop(&td);
    } else if (strcmp(method, "textDocument/didChange") == 0) {
        BloomValue td = map_get(&paramsv, "textDocument");
        char *uri = jget_str_dup(&td, "uri");
        BloomValue changes = map_get(&paramsv, "contentChanges");
        char *text = NULL;
        if (changes.type == VAL_LIST && changes.list.len > 0)
            text = jget_str_dup(&changes.list.items[0], "text");
        if (uri) {
            if (text) {
                Doc *d = doc_set(uri, text);
                if (d) publish_diagnostics(d);
            } else {
                Doc *d = doc_find(uri);
                if (d) publish_diagnostics(d);
            }
        }
        free(uri);
        free(text);
        value_drop(&changes);
        value_drop(&td);
    } else if (strcmp(method, "textDocument/didSave") == 0) {
        BloomValue td = map_get(&paramsv, "textDocument");
        char *uri = jget_str_dup(&td, "uri");
        if (uri) {
            Doc *d = doc_find(uri);
            if (d) publish_diagnostics(d);
        }
        free(uri);
        value_drop(&td);
    } else if (strcmp(method, "textDocument/didClose") == 0) {
        BloomValue td = map_get(&paramsv, "textDocument");
        char *uri = jget_str_dup(&td, "uri");
        if (uri) {
            doc_remove(uri);
            publish_diagnostics_uri(uri, NULL);
        }
        free(uri);
        value_drop(&td);
    } else if (strcmp(method, "textDocument/hover") == 0) {
        if (has_id) handle_hover(&idv, &paramsv);
    } else if (strcmp(method, "textDocument/completion") == 0) {
        if (has_id) handle_completion(&idv, &paramsv);
    } else {
        if (has_id) send_error(&idv, -32601, "method not found");
    }

    value_drop(&paramsv);
    value_drop(&idv);
    value_drop(&methodv);
    value_drop(&msg);
}

int main(void) {
    char *body = NULL;
    size_t blen = 0;
    int r;

    while (!g_exit_requested && (r = read_message(&body, &blen)) != 0) {
        if (r == 2) continue;
        handle_message(body, blen);
        free(body);
        body = NULL;
    }
    free(body);
    docs_free();
    return (g_shutdown_requested && g_exit_requested) ? 0 : (g_exit_requested ? 1 : 0);
}
