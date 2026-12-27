/* sjit/sjit.c — SJIT Stage 1 runtime: switches, sites, spec cache, stats. */
#include "sjit_internal.h"
#include "sjit.h"
#include "sjit_rt.h"      /* sjit_rt_abort_settle (U1b) */
#include "../bx_tls.h"
#include "../parser.h"
#include "../error.h"      /* ErrorGuard, error_rethrow (U1/U1b) */

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>

#include <stdlib.h>
#include <string.h>

/* U1b: copy the owned cells out of a dead native frame after a helper
   longjmp.  This MUST stay a tiny, call-free function compiled without ASan
   instrumentation: the dead frame starts only 64 bytes below the rsp of the
   call that entered native code, so any larger stack frame (e.g. an ASan
   check or unpoison call emitted for an instrumented load) would overwrite
   cells not yet read, and ASan would otherwise flag the read itself as a
   stack-buffer-underflow.  The frame is plain memory (longjmp restored only
   rsp/rbp/callee-saved registers). */
#if defined(__GNUC__)
__attribute__((no_sanitize_address, noinline))
#endif
static void sjit_dead_copy(const SjitSlot *ds, int n, const char *base, SjitSnap *out) {
    for (int i = 0; i < n; i++) {
        const char *cell = base + ds[i].off;
        if (ds[i].kind == SJIT_SLOT_BOX) out[i].box = *(const BloomValue *)cell;
        else memcpy(&out[i].bits, cell, sizeof(unsigned long long));
    }
}

static BX_TLS unsigned long g_entries;
static BX_TLS unsigned long g_native;
static BX_TLS unsigned long g_deopt;
static BX_TLS unsigned long g_errors;
static BX_TLS unsigned long g_declined;
static BX_TLS unsigned long g_compiled;

static BX_TLS int g_inited;   /* per-thread lazy init guard */
static int g_enabled;
static int g_mark_env;

static void sjit_stats_dump(void) {
    const char *s = getenv("BLOOMX_SJIT_STATS");
    if (!(s && s[0] && strcmp(s, "0") != 0)) return;
    fprintf(stderr,
            "sjit: entries=%lu native=%lu deopt=%lu errors=%lu declined=%lu compiled=%lu\n",
            g_entries, g_native, g_deopt, g_errors, g_declined, g_compiled);
}

static void ensure_init(void) {
    if (g_inited) return;
    g_inited = 1;
    const char *e = getenv("BLOOMX_SJIT");
    if (e && e[0] && strcmp(e, "0") != 0) g_enabled = 1;
    const char *m = getenv("BLOOMX_SJIT_MARK");
    if (m && m[0] && strcmp(m, "0") != 0) g_mark_env = 1;
}

__attribute__((constructor)) static void sjit_init(void) {
    ensure_init();
    atexit(sjit_stats_dump);
}

int sjit_enabled(void) {
    ensure_init();
    return g_enabled;
}

int sjit_mark_enabled(void) {
    ensure_init();
    return g_enabled || g_mark_env;
}

/* Legacy Stage 0 markers (idx 0xFF): always decline, VM runs the body. */
int sjit_enter(SjitSiteKind kind, int line, int col) {
    (void)kind; (void)line; (void)col;
    g_entries++;
    g_declined++;
    return 0;
}

/* ── Compile-time shape check ─────────────────────────────────────────────── */

#define K_SCALAR  0
#define K_LIST    1
#define K_MAP     2
#define K_UNKNOWN 3

typedef struct Shape {
    const char *names[64];
    uint8_t kinds[64];    /* K_* per variable; params are K_UNKNOWN */
    int n;
    int uses_lists;       /* body touches Stage 3 list constructs */
    int uses_maps;        /* body touches Stage 4 map constructs */
    int in_loop;          /* Stage 6b: compiling a whole-loop site body */
    int in_block;         /* Stage 6c: compiling a top-level if block site */
} Shape;

static void shape_mark_list(Shape *sh) { sh->uses_lists = 1; }
static void shape_mark_map(Shape *sh)  { sh->uses_maps = 1; }

static int shape_find(const Shape *sh, const char *name) {
    if (!name) return -1;
    for (int i = 0; i < sh->n; i++)
        if (strcmp(sh->names[i], name) == 0) return i;
    return -1;
}

/* VM compile-time special forms / literal builtins.  A call to one of these
   names is always handled by the VM compiler no matter what the env binds,
   so SJIT never treats it as a candidate user-function call (Stage 5a).
   Namespaced builtins contain '.' and are excluded separately. */
static int shape_vm_builtin_name(const char *name) {
    static const char *const names[] = {
        "exit", "write", "assert", "swap", "read", "type", "help", "len",
        "push", "eval", "str", "int", "float", "bool", "sqrt", "pow", "abs",
        "floor", "ceil", "time", "read_file", "write_file"
    };
    if (!name) return 1;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(name, names[i]) == 0) return 1;
    return 0;
}

static int shape_builtin(const char *name, int argc) {
    if ((!strcmp(name, "len") || !strcmp(name, "str.len")) && argc == 1) return 1;
    if ((!strcmp(name, "str.from") || !strcmp(name, "str.upper") ||
         !strcmp(name, "str.lower") || !strcmp(name, "str.trim") ||
         !strcmp(name, "str.bytes")) && argc == 1) return 1;
    if ((!strcmp(name, "str.starts_with") || !strcmp(name, "str.ends_with") ||
         !strcmp(name, "str.has") || !strcmp(name, "str.index") ||
         !strcmp(name, "str.repeat") || !strcmp(name, "str.split") ||
         !strcmp(name, "str.join") || !strcmp(name, "str.char")) && argc == 2) return 1;
    if (!strcmp(name, "str.replace") && argc == 3) return 1;
    if ((!strcmp(name, "list.len") || !strcmp(name, "list.first") ||
         !strcmp(name, "list.last") || !strcmp(name, "list.pop") ||
         !strcmp(name, "list.sort")) && argc == 1) return 1;
    if (!strcmp(name, "list.push") && argc == 2) return 1;
    if (!strcmp(name, "list.slice") && argc == 3) return 1;
    if (!strcmp(name, "list.merge") && argc == 2) return 1;
    if ((!strcmp(name, "map.len") || !strcmp(name, "map.keys") ||
         !strcmp(name, "map.vals")) && argc == 1) return 1;
    if ((!strcmp(name, "map.get") || !strcmp(name, "map.has") ||
         !strcmp(name, "map.del")) && argc == 2) return 1;
    if (!strcmp(name, "map.merge") && argc == 2) return 1;
    return 0;
}

/* Returns K_* on success or -1 if the expression shape is unsupported. */
static int shape_expr(Shape *sh, ASTNode *n) {
    if (!n) return -1;
    switch (n->type) {
        case NODE_STRING_LIT:
        case NODE_INT_LIT:
        case NODE_FLOAT_LIT:
        case NODE_BOOL_LIT:
        case NODE_NONE_LIT:
            return K_SCALAR;
        case NODE_IDENTIFIER: {
            int i = shape_find(sh, n->str_val);
            if (i >= 0) return (int)sh->kinds[i];
            /* Stage 5c candidate captured/free variable: shape-only; the
               compiler resolves it in the live closure env at specialization
               time and declines unless it is a supported data binding. */
            if (!n->str_val || !n->str_val[0] || strchr(n->str_val, '.') ||
                shape_vm_builtin_name(n->str_val))
                return -1;
            return K_UNKNOWN;
        }
        case NODE_LIST: {
            if (n->child_count > 255) return -1;
            shape_mark_list(sh);
            for (int i = 0; i < n->child_count; i++)
                if (shape_expr(sh, n->children[i]) < 0) return -1;
            return K_LIST;
        }
        case NODE_MAP_LIT: {
            if (n->child_count % 2 != 0 || n->child_count / 2 > 255) return -1;
            shape_mark_map(sh);
            for (int i = 0; i < n->child_count; i += 2) {
                ASTNode *kn = n->children[i];
                if (!kn || kn->type != NODE_STRING_LIT) return -1;
                if (shape_expr(sh, n->children[i + 1]) < 0) return -1;
            }
            return K_MAP;
        }
        case NODE_INDEX: {
            if (n->child_count != 2) return -1;
            int bk = shape_expr(sh, n->children[0]);
            if (bk < 0) return -1;
            if (shape_expr(sh, n->children[1]) < 0) return -1;
            if (bk == K_LIST) shape_mark_list(sh);
            else if (bk == K_MAP) shape_mark_map(sh);
            else { shape_mark_list(sh); shape_mark_map(sh); }
            return K_SCALAR;
        }
        case NODE_BINARY_OP: {
            const char *op = n->str_val ? n->str_val : "";
            if (n->child_count != 2) return -1;
            if (strcmp(op, "+") != 0 && strcmp(op, "-") != 0 &&
                strcmp(op, "*") != 0 && strcmp(op, "/") != 0 &&
                strcmp(op, "%") != 0 &&
                strcmp(op, "==") != 0 &&
                strcmp(op, "!=") != 0 && strcmp(op, "<|") != 0 &&
                strcmp(op, "|>") != 0 && strcmp(op, "<=") != 0 &&
                strcmp(op, ">=") != 0 &&
                strcmp(op, "and") != 0 && strcmp(op, "or") != 0) return -1;
            if (shape_expr(sh, n->children[0]) < 0) return -1;
            if (shape_expr(sh, n->children[1]) < 0) return -1;
            return K_SCALAR;
        }
        case NODE_UNARY_OP: {
            if (n->child_count != 1 || !n->str_val) return -1;
            if (strcmp(n->str_val, "-") != 0 && strcmp(n->str_val, "not") != 0)
                return -1;
            return shape_expr(sh, n->children[0]) < 0 ? -1 : K_SCALAR;
        }
        case NODE_CALL: {
            const char *name = n->str_val;
            if (!name) return -1;
            if (shape_builtin(name, n->child_count)) {
                for (int i = 0; i < n->child_count; i++)
                    if (shape_expr(sh, n->children[i]) < 0) return -1;
                if (strncmp(name, "list.", 5) == 0 ||
                    strcmp(name, "str.split") == 0 || strcmp(name, "str.join") == 0)
                    shape_mark_list(sh);
                if (strncmp(name, "map.", 4) == 0) shape_mark_map(sh);
                if (strcmp(name, "str.split") == 0 ||
                    strcmp(name, "list.slice") == 0 ||
                    strcmp(name, "list.merge") == 0 ||
                    strcmp(name, "map.keys") == 0 || strcmp(name, "map.vals") == 0) {
                    if (strcmp(name, "map.keys") == 0 || strcmp(name, "map.vals") == 0)
                        shape_mark_list(sh);
                    return K_LIST;
                }
                if (strcmp(name, "map.merge") == 0) return K_MAP;
                return K_SCALAR;
            }
            /* Stage 5a candidate direct call to a known function: a plain
               (non-namespaced) name that is not a VM builtin/special form.
               Shape-only: the compiler resolves the name in the live env at
               specialization time and inlines only a proven pure leaf
               callee; anything else declines the whole caller to the VM.
               The result type is unknown here (K_UNKNOWN). */
            if (strchr(name, '.') || shape_vm_builtin_name(name)) return -1;
            if (n->child_count > SJIT_MAX_PARAMS) return -1;
            for (int i = 0; i < n->child_count; i++)
                if (shape_expr(sh, n->children[i]) < 0) return -1;
            return K_UNKNOWN;
        }
        default:
            return -1;
    }
}

static int shape_stmt(Shape *sh, ASTNode *n, int in_if);

static int shape_block(Shape *sh, ASTNode *blk, int in_if) {
    if (!blk || blk->type != NODE_BLOCK) return 0;
    for (int i = 0; i < blk->child_count; i++) {
        if (!shape_stmt(sh, blk->children[i], in_if)) return 0;
        if (blk->children[i]->type == NODE_RETURN && i + 1 < blk->child_count)
            return 0;
    }
    return 1;
}

static int shape_stmt(Shape *sh, ASTNode *n, int in_if) {
    if (!n) return 0;
    switch (n->type) {
        case NODE_LETX: {
            if (n->child_count != 1 || !n->str_val) return 0;
            if (shape_find(sh, n->str_val) >= 0) return 0;
            ASTNode *rhs = n->children[0];
            int k = shape_expr(sh, rhs);
            if (k < 0) {
                /* Stage 5b candidate `letx f: g` function alias: g is a
                   plain non-builtin identifier that is not a shape local.
                   Shape-only; the compiler resolves g in the live env at
                   specialization time and declines unless it is a function
                   with an inlinable pure leaf body. */
                if (!rhs || rhs->type != NODE_IDENTIFIER || !rhs->str_val ||
                    !rhs->str_val[0] || strchr(rhs->str_val, '.') ||
                    shape_vm_builtin_name(rhs->str_val) ||
                    shape_find(sh, rhs->str_val) >= 0)
                    return 0;
                k = K_UNKNOWN;
            }
            if (sh->n >= 64) return 0;
            sh->kinds[sh->n] = (uint8_t)k;
            sh->names[sh->n++] = n->str_val;
            return 1;
        }
        case NODE_ASSIGN: {
            if (n->child_count != 1) return 0;
            int i = shape_find(sh, n->str_val);
            int k = shape_expr(sh, n->children[0]);
            if (k < 0) return 0;
            if (i < 0) {
                /* Stage 5c candidate assignment to a captured variable. */
                if (!n->str_val || !n->str_val[0] || strchr(n->str_val, '.') ||
                    shape_vm_builtin_name(n->str_val))
                    return 0;
                return 1;
            }
            if (k == K_LIST || k == K_MAP) sh->kinds[i] = (uint8_t)k;
            return 1;
        }
        case NODE_RETURN:
            if (sh->in_loop || sh->in_block) return 0;   /* v1: no return in loop/block */
            return n->child_count == 1 && shape_expr(sh, n->children[0]) >= 0;
        case NODE_BREAK:
        case NODE_CONTINUE:
            return sh->in_loop && n->child_count == 0;
        case NODE_IF: {
            int cnt = n->child_count;
            if (cnt < 2) return 0;
            int has_else = (cnt % 2) == 1;
            int pairs = has_else ? (cnt - 1) / 2 : cnt / 2;
            /* Polish 4: each condition and branch sees the pre-if locals,
               plus locals declared inside that branch only; branch locals
               do not leak to sibling branches or after the if. */
            Shape base = *sh;
            int ul = 0, um = 0;
            for (int p = 0; p < pairs; p++) {
                Shape cond_sh = base;
                if (shape_expr(&cond_sh, n->children[2 * p]) < 0) return 0;
                Shape br_sh = base;
                if (!shape_block(&br_sh, n->children[2 * p + 1], 1)) return 0;
                ul |= cond_sh.uses_lists | br_sh.uses_lists;
                um |= cond_sh.uses_maps  | br_sh.uses_maps;
            }
            if (has_else) {
                Shape br_sh = base;
                if (!shape_block(&br_sh, n->children[cnt - 1], 1)) return 0;
                ul |= br_sh.uses_lists;
                um |= br_sh.uses_maps;
            }
            sh->uses_lists |= ul;
            sh->uses_maps  |= um;
            return 1;
        }
        case NODE_INDEX_ASSIGN: {
            if (n->child_count != 3) return 0;
            ASTNode *base = n->children[0];
            if (!base || base->type != NODE_IDENTIFIER || !base->str_val) return 0;
            int bi = shape_find(sh, base->str_val);
            if (bi < 0) {
                /* Stage 5c candidate captured list/map index assignment. */
                if (!base->str_val[0] || strchr(base->str_val, '.') ||
                    shape_vm_builtin_name(base->str_val))
                    return 0;
                shape_mark_list(sh); shape_mark_map(sh);
            } else if (sh->kinds[bi] == K_LIST) shape_mark_list(sh);
            else if (sh->kinds[bi] == K_MAP) shape_mark_map(sh);
            else { shape_mark_list(sh); shape_mark_map(sh); }
            return shape_expr(sh, n->children[1]) >= 0 &&
                   shape_expr(sh, n->children[2]) >= 0;
        }
        case NODE_CALL:
        case NODE_INDEX:
            return shape_expr(sh, n) >= 0;
        default:
            return 0;
    }
}

static int shape_func_ok(ASTNode *fn, int *uses_lists, int *uses_maps) {
    *uses_lists = 0;
    *uses_maps = 0;
    if (!fn || fn->type != NODE_FUNC) return 0;
    if (fn->param_count < 0 || fn->param_count > SJIT_MAX_PARAMS) return 0;
    if (fn->child_count < 1 || !fn->children[0]) return 0;
    if (fn->param_defaults) {
        for (int i = 0; i < fn->param_count; i++)
            if (fn->param_defaults[i]) return 0;
    }
    Shape sh;
    memset(&sh, 0, sizeof sh);
    for (int i = 0; i < fn->param_count; i++) {
        if (!fn->param_names || !fn->param_names[i]) return 0;
        sh.kinds[sh.n] = K_UNKNOWN;
        sh.names[sh.n++] = fn->param_names[i];
    }
    int ok = shape_block(&sh, fn->children[0], 0);
    *uses_lists = ok ? sh.uses_lists : 0;
    *uses_maps = ok ? sh.uses_maps : 0;
    return ok;
}

/* Stage 6b + Polish 3: whole-loop shape for `cycle while`, `cycle N` and
   `cycle each`.  Nested loops are rejected by shape_stmt's default arm
   (NODE_LOOP_*), returns and try/catch too.  Free names become K_UNKNOWN
   candidates that the compiler resolves as guarded captures at
   specialization time.  `@throttle` and map iteration decline to the VM;
   the compiler still checks iterator/count types at specialization time. */
static int shape_loop_ok(ASTNode *loop, int *uses_lists, int *uses_maps) {
    *uses_lists = 0;
    *uses_maps = 0;
    if (!loop || loop->child_count != 2) return 0;
    if (loop->type != NODE_LOOP_WHILE && loop->type != NODE_LOOP_TIMES &&
        loop->type != NODE_LOOP_EACH)
        return 0;
    Shape sh;
    memset(&sh, 0, sizeof sh);
    sh.in_loop = 1;
    if (loop->type == NODE_LOOP_EACH) {
        if (loop->throttle) return 0;              /* VM-visible sleeps */
        ASTNode *it = loop->children[0];
        if (!it || it->type == NODE_MAP_LIT) return 0;
        int k = shape_expr(&sh, it);
        if (k < 0 || k == K_MAP) return 0;
        if (k == K_LIST) shape_mark_list(&sh);
        if (!loop->str_val || !loop->str_val[0]) return 0;
        if (shape_find(&sh, loop->str_val) >= 0) return 0;
        if (sh.n >= 64) return 0;
        sh.kinds[sh.n] = K_SCALAR;
        sh.names[sh.n++] = loop->str_val;
        if (loop->index_var) {
            if (!loop->index_var[0] ||
                strcmp(loop->index_var, loop->str_val) == 0 ||
                shape_find(&sh, loop->index_var) >= 0 ||
                sh.n >= 64)
                return 0;
            sh.kinds[sh.n] = K_SCALAR;
            sh.names[sh.n++] = loop->index_var;
        }
    } else if (shape_expr(&sh, loop->children[0]) < 0) {
        return 0;
    }
    if (!shape_block(&sh, loop->children[1], 0)) return 0;
    *uses_lists = sh.uses_lists;
    *uses_maps = sh.uses_maps;
    return 1;
}

/* Stage 6c: top-level if/elif/else block shape.  Same subset as a loop body
   (if/assign/index-assign/builtins/inlined calls); `letx` inside branches,
   loops, returns, try/catch and closures are declined to the VM. */
static int shape_block_site_ok(ASTNode *if_ast, int *uses_lists, int *uses_maps) {
    *uses_lists = 0;
    *uses_maps = 0;
    if (!if_ast || if_ast->type != NODE_IF) return 0;
    Shape sh;
    memset(&sh, 0, sizeof sh);
    sh.in_block = 1;
    if (!shape_stmt(&sh, if_ast, 0)) return 0;
    *uses_lists = sh.uses_lists;
    *uses_maps = sh.uses_maps;
    return 1;
}

/* ── Sites ────────────────────────────────────────────────────────────────── */

void *sjit_site_new_block(ASTNode *if_ast) {
    int uses_lists = 0, uses_maps = 0;
    if (!shape_block_site_ok(if_ast, &uses_lists, &uses_maps)) return NULL;
    ASTNode *copy = ast_clone(if_ast);
    if (!copy) return NULL;
    struct SjitSite *site = (struct SjitSite *)calloc(1, sizeof(*site));
    if (!site) { ast_free(copy); return NULL; }
    site->kind = SJIT_SITE_TOPBLOCK;
    site->ast = copy;
    site->owns_ast = 1;
    site->pcount = 0;
    site->line = if_ast->line;
    site->col = if_ast->col;
    site->uses_lists = uses_lists;
    site->uses_maps = uses_maps;
    return site;
}

void *sjit_site_new_loop(ASTNode *loop_ast) {
    int uses_lists = 0, uses_maps = 0;
    if (!shape_loop_ok(loop_ast, &uses_lists, &uses_maps)) return NULL;
    ASTNode *copy = ast_clone(loop_ast);
    if (!copy) return NULL;
    struct SjitSite *site = (struct SjitSite *)calloc(1, sizeof(*site));
    if (!site) { ast_free(copy); return NULL; }
    site->kind = SJIT_SITE_LOOP;
    site->ast = copy;
    site->owns_ast = 1;
    site->pcount = 0;
    site->line = loop_ast->line;
    site->col = loop_ast->col;
    site->uses_lists = uses_lists;
    site->uses_maps = uses_maps;
    return site;
}

void *sjit_site_new_func(ASTNode *fn_ast) {
    int uses_lists = 0, uses_maps = 0;
    if (!shape_func_ok(fn_ast, &uses_lists, &uses_maps)) return NULL;
    struct SjitSite *site = (struct SjitSite *)calloc(1, sizeof(*site));
    if (!site) return NULL;
    site->kind = SJIT_SITE_FUNC;
    site->ast = fn_ast;
    site->pcount = fn_ast->param_count;
    site->line = fn_ast->line;
    site->col = fn_ast->col;
    site->uses_lists = uses_lists;
    site->uses_maps = uses_maps;
    return site;
}

/* Release everything a specialization owns: its code buffer and any
   compile-time map-literal templates (each template is dropped through the
   normal refcount path; arrays shared with live returned maps survive until
   their last reference goes away). */
static void spec_release_owned(SjitSpec *s) {
    if (s->buf) {
        jitbuf_free(s->buf);
        s->buf = NULL;
    }
    if (s->templates) {
        for (int i = 0; i < s->template_count; i++)
            value_drop(&s->templates[i]);
        free(s->templates);
        s->templates = NULL;
        s->template_count = 0;
    }
    if (s->slots) {
        free(s->slots);
        s->slots = NULL;
        s->slot_count = 0;
    }
}

void sjit_site_free(void *vs) {
    struct SjitSite *site = (struct SjitSite *)vs;
    if (!site) return;
    for (int i = 0; i < site->spec_count; i++)
        spec_release_owned(&site->specs[i]);
    if (site->owns_ast && site->ast) ast_free(site->ast);
    free(site);
}

void sjit_site_set_owned(void *vs) {
    struct SjitSite *site = (struct SjitSite *)vs;
    if (site) site->owned = 1;
}

int sjit_site_owned(const void *vs) {
    const struct SjitSite *site = (const struct SjitSite *)vs;
    return site ? site->owned : 0;
}

const char *sjit_site_label(const void *vs) {
    const struct SjitSite *site = (const struct SjitSite *)vs;
    if (!site) return "func:declined";
    if (site->kind == SJIT_SITE_LOOP || site->kind == SJIT_SITE_TOPBLOCK) {
        const char *p = site->kind == SJIT_SITE_LOOP ? "loop" : "block";
        if (!strcmp(p, "loop")) {
            if (site->uses_lists && site->uses_maps) return "loop:strings+lists+maps";
            if (site->uses_maps)  return "loop:strings+maps";
            if (site->uses_lists) return "loop:strings+lists";
            return "loop:strings";
        }
        if (site->uses_lists && site->uses_maps) return "block:strings+lists+maps";
        if (site->uses_maps)  return "block:strings+maps";
        if (site->uses_lists) return "block:strings+lists";
        return "block:strings";
    }
    if (site->uses_lists && site->uses_maps) return "func:strings+lists+maps";
    if (site->uses_maps)  return "func:strings+maps";
    if (site->uses_lists) return "func:strings+lists";
    return "func:strings";
}

/* ── Entry guard / spec cache / native call ───────────────────────────────── */

static int guard_ok(const SjitSpec *s, const BloomValue *args, int argc) {
    if (s->pcount != argc) return 0;
    for (int i = 0; i < argc; i++) {
        /* The entry guard: one tag check per argument. */
        if ((int)args[i].type != (int)s->atypes[i]) return 0;
        /* Stage 5b: a function-valued parameter must be the exact same
           function value (body/chunk/closure env/arity) that was observed
           when this specialization inlined its calls. */
        if (s->atypes[i] == VAL_FUNC) {
            if ((const void *)args[i].func.body != s->fbody[i]) return 0;
            if ((const void *)args[i].func.chunk != s->fchunk[i]) return 0;
            if ((const void *)args[i].func.closure_env != s->fenv[i]) return 0;
            if (args[i].func.pcount != s->fpcount[i]) return 0;
        }
    }
    return 1;
}

/* Stage 5c: the runtime Env a capture environment comes from.  SELF is the
   lookup env passed by the VM hook; PARAM i is the closure_env of argument i
   (guard_ok already compared it pointer-wise with the compiled value); REQ j
   is the closure_env of requirement j (reqs_ok compared it pointer-wise).
   Every pointer was proven non-NULL at compile time and matched on entry. */
static Env *capenv_of_spec(const SjitSpec *s, int ei, Env *lookup_env) {
    if (ei < 0 || ei >= s->capenv_count) return NULL;
    const SjitCapEnv *ce = &s->capenvs[ei];
    if (ce->kind == SJIT_CAPENV_SELF) return lookup_env;
    if (ce->kind == SJIT_CAPENV_PARAM) {
        if (ce->index >= s->pcount) return NULL;
        return (Env *)s->fenv[ce->index];
    }
    if (ce->kind == SJIT_CAPENV_REQ) {
        if (ce->index >= s->req_count) return NULL;
        return (Env *)s->reqs[ce->index].fenv;
    }
    return NULL;
}

/* Run one validated spec.  Returns 1 = native result in ex->ret, -1 =
   runtime error in ex, 0 = a captured binding failed entry validation (the
   caller counts it as a deopt and falls back to the VM; nothing ran).
   Captured values are validated and cloned into a stack snapshot array
   before the call; written captures are exported back by the native
   epilogue and moved into their env slots afterwards (on success and on
   error alike).  Native code never touches env storage itself. */
/* Stage 6b: container guard for a loop capture.  Element/value types must
   match the compile-time knowledge (an empty container is fine).  A tracked
   capture map must contain every required compile-time key (Polish 4: the
   pre-body key set; extra keys added by the body are allowed). */
static int cap_container_ok(const SjitCap *cp, const BloomValue *slot) {
    if (!cp->guards_container) return 1;
    if (slot->type == VAL_LIST) {
        if (cp->elem == ELEM_UNSET) return 1;
        for (int i = 0; i < slot->list.len; i++)
            if ((uint8_t)slot->list.items[i].type != cp->elem) return 0;
        return 1;
    }
    if (slot->type == VAL_MAP) {
        for (int s = 0; s < slot->map.cap; s++) {
            if (slot->map.states[s] != 1) continue;
            if (cp->elem != ELEM_UNSET &&
                (uint8_t)slot->map.vals[s].type != cp->elem) return 0;
        }
        if (cp->map_guard_keys) {
            for (int k = 0; k < cp->map_nkeys; k++) {
                const char *want = cp->map_keys[k];
                if (!want) return 0;
                int found = 0;
                for (int s = 0; s < slot->map.cap; s++) {
                    if (slot->map.states[s] != 1) continue;
                    if (slot->map.keys[s] && strcmp(want, slot->map.keys[s]) == 0) {
                        found = 1; break;
                    }
                }
                if (!found) return 0;
            }
        }
        return 1;
    }
    return 1;
}

static void run_spec_finish(SjitSpec *s, BloomValue *capbuf,
                            BloomValue **slots, int nc, int export) {
    for (int i = 0; i < nc; i++) {
        if (export && s->caps[i].written && slots[i]) {
            value_drop(slots[i]);
            *slots[i] = capbuf[i];
            memset(&capbuf[i], 0, sizeof(capbuf[i]));
            capbuf[i].type = VAL_NONE;
        }
        value_drop(&capbuf[i]);
    }
}

static int run_spec(SjitSpec *s, const BloomValue *args, Env *lookup_env,
                    SjitExec *ex) {
    BloomValue capbuf[SJIT_MAX_CAPS];
    BloomValue *slots[SJIT_MAX_CAPS];
    int nc = s->cap_count;
    if (nc < 0 || nc > SJIT_MAX_CAPS) return 0;
    for (int i = 0; i < nc; i++) {
        capbuf[i].type = VAL_NONE;
        slots[i] = NULL;
    }
    /* ex is cleared before the guard: frame_base stays NULL (so the settle
       is a no-op) until the native prologue records rbp. */
    memset(ex, 0, sizeof(*ex));
    ex->args = args;
    ex->caps = nc > 0 ? capbuf : NULL;
    /* U1/U1b: a helper longjmp out of native code (e.g. bx_alloc_fail on the
       per-request allocation ceiling) discards the native frame, so the
       epilogue that exports written captures and releases owned cells never
       runs.  Guard the clone loop and the native call: the handler copies
       the owned cells out of the dead frame without calling anything, then
       settles them (exporting written captures to their env slots, releasing
       every other owned cell), releases the snapshot clones and continues
       the unwind. */
    ErrorGuard g;
    error_guard_push(&g);
    SjitSnap snaps[SJIT_MAX_ABORT_SLOTS];   /* filled only on the abort path */
    if (setjmp(g.jmp) != 0) {
        /* First pass: copy the owned cells out of the dead frame WITHOUT
           calling anything (a call's frame would reuse that stack and
           overwrite cells not yet read).  This code runs in run_spec's own
           frame, which lies above the dead frame. */
        int ns = 0;
        if (ex->frame_base && s->slot_count > 0 &&
            s->slot_count <= SJIT_MAX_ABORT_SLOTS) {
            sjit_dead_copy(s->slots, s->slot_count,
                           (const char *)ex->frame_base, snaps);
            ns = s->slot_count;
        }
        error_guard_pop(&g);
        if (ns > 0)
            sjit_rt_abort_settle(s->slots, snaps, ns, slots, s->caps, nc);
        run_spec_finish(s, capbuf, slots, nc, 0);
        error_rethrow();
    }
    for (int i = 0; i < nc; i++) {
        const SjitCap *cp = &s->caps[i];
        Env *env = capenv_of_spec(s, cp->env, lookup_env);
        if (!env) goto cap_fail;
        BloomValue *slot = env_get_ptr(env, cp->name);
        if (!slot || (int)slot->type != (int)cp->type) goto cap_fail;
        if (!cap_container_ok(cp, slot)) goto cap_fail;
        /* Captures from different environments that resolve to the very same
           env slot (a module/outer binding seen through two capenvs) alias
           at runtime even though they are distinct compile-time bindings.
           Native code keeps one cell per capture and exports them in index
           order, which would lose program-order writes and let one cell go
           stale.  Decline to the VM instead; distinct slots (shadowing)
           stay native and are exact. */
        for (int j = 0; j < i; j++)
            if (slots[j] == slot && strcmp(s->caps[j].name, cp->name) == 0)
                goto cap_fail;
        slots[i] = slot;
        capbuf[i] = value_clone(*slot);
    }
    int (*fn)(SjitExec *) = (int (*)(SjitExec *))s->code;
    int rc = fn(ex);
    error_guard_pop(&g);
    run_spec_finish(s, capbuf, slots, nc, 1);
    if (rc == 0) {
        g_native++;
        return 1;
    }
    g_errors++;
    return -1;
cap_fail:
    error_guard_pop(&g);
    run_spec_finish(s, capbuf, slots, nc, 0);
    return 0;
}

static int spec_cache_put(struct SjitSite *site, const SjitSpec *spec) {
    int idx;
    if (site->spec_count < SJIT_MAX_SPECS) {
        idx = site->spec_count++;
    } else {
        idx = 0;
        for (int i = 1; i < site->spec_count; i++)
            if (site->specs[i].stamp < site->specs[idx].stamp) idx = i;
        spec_release_owned(&site->specs[idx]);
    }
    site->specs[idx] = *spec;
    site->specs[idx].stamp = ++site->lru;
    return idx;
}

static int sig_is_bad(const struct SjitSite *site, uint64_t sig) {
    for (int i = 0; i < site->bad_count; i++)
        if (site->bad_sigs[i] == sig) return 1;
    return 0;
}

static void mark_bad_sig(struct SjitSite *site, uint64_t sig) {
    if (sig_is_bad(site, sig)) return;
    if (site->bad_count < SJIT_MAX_BAD) {
        site->bad_sigs[site->bad_count++] = sig;
    } else {
        memmove(&site->bad_sigs[0], &site->bad_sigs[1],
                (size_t)(SJIT_MAX_BAD - 1) * sizeof(uint64_t));
        site->bad_sigs[SJIT_MAX_BAD - 1] = sig;
    }
}

/* Stage 5a entry requirements: every inlined callee name must still resolve
   in the caller's lookup env to the exact same function value that was
   compiled in.  Checked on every native entry (cached spec or fresh
   compile); a mismatch falls back to the VM, which resolves and calls the
   live binding itself. */
static int reqs_ok(const SjitSpec *s, Env *lookup_env) {
    if (s->req_count == 0) return 1;
    if (!lookup_env) return 0;
    for (int i = 0; i < s->req_count; i++) {
        const SjitReq *r = &s->reqs[i];
        BloomValue *slot = env_get_ptr(lookup_env, r->name);
        if (!slot || slot->type != VAL_FUNC) return 0;
        if ((const void *)slot->func.body != r->body) return 0;
        if ((const void *)slot->func.chunk != r->chunk) return 0;
        if ((const void *)slot->func.closure_env != r->fenv) return 0;
        if (slot->func.pcount != r->pcount) return 0;
    }
    return 1;
}

/* Keep these three wrappers out of line.  With LTO, sjit_loop_call and
   sjit_block_call get inlined into vm_run and add ~5 KB each to its C stack
   frame; that cuts the nested eval() ceiling on an 8 MB stack from the
   documented 256 levels to about 190. */
__attribute__((noinline))
int sjit_func_call(void *vs, const BloomValue *args, int argc,
                   Env *lookup_env, SjitExec *ex) {
    struct SjitSite *site = (struct SjitSite *)vs;
    g_entries++;
    if (!site || argc != site->pcount || argc > SJIT_MAX_PARAMS) {
        g_declined++;
        return 0;
    }

    uint8_t atypes[SJIT_MAX_PARAMS];
    int supported = 1;
    int has_func = 0;
    for (int i = 0; i < argc; i++) {
        ValueType t = args[i].type;
        if (t != VAL_STR && t != VAL_INT && t != VAL_BOOL && t != VAL_FLOAT &&
            t != VAL_FUNC) {
            supported = 0;
            break;
        }
        if (t == VAL_FUNC) has_func = 1;
        atypes[i] = (uint8_t)t;
    }
    if (!supported) {
        if (site->spec_count > 0) g_deopt++;
        else g_declined++;
        return 0;
    }

    uint64_t sig = sjit_sig_of(atypes, argc);

    /* Cached specialization for these argument types (and, for function
       values, the same observed callee identities)?  A different function
       value is an inline-cache miss: fall through and compile another spec
       for the same signature, up to the LRU spec cap. */
    for (int i = 0; i < site->spec_count; i++) {
        if (site->specs[i].sig == sig && guard_ok(&site->specs[i], args, argc)) {
            site->specs[i].stamp = ++site->lru;
            if (!reqs_ok(&site->specs[i], lookup_env)) {
                g_deopt++;
                return 0;
            }
            {
                int r = run_spec(&site->specs[i], args, lookup_env, ex);
                if (r == 0) { g_deopt++; return 0; }
                return r;
            }
        }
    }

    /* Bad-signature caching is only for type-only signatures; a func-typed
       signature can compile for a different callee identity. */
    if (!has_func && sig_is_bad(site, sig)) {
        if (site->spec_count > 0) g_deopt++;
        else g_declined++;
        return 0;
    }

    /* First time for this signature/identity: compile one specialization. */
    SjitSpec spec;
    if (!sjit_compile_spec(site, atypes, argc, args, lookup_env, &spec)) {
        if (!has_func) mark_bad_sig(site, sig);
        if (site->spec_count > 0) g_deopt++;
        else g_declined++;
        return 0;
    }
    g_compiled++;
    int idx = spec_cache_put(site, &spec);
    if (!guard_ok(&site->specs[idx], args, argc) ||
        !reqs_ok(&site->specs[idx], lookup_env)) {
        g_deopt++;
        return 0;
    }
    {
        int r = run_spec(&site->specs[idx], args, lookup_env, ex);
        if (r == 0) { g_deopt++; return 0; }
        return r;
    }
}

/* ── Stage 6b: whole-loop entry hook ──────────────────────────────────────── */

/* Fingerprint of the visible env state used only for the bad-signature
   cache: a declined loop shape is not recompiled until some binding name,
   type or container summary changes.  (Coarser or finer choices only
   affect how often a decline is retried, never correctness.) */
static uint64_t loop_env_fp(Env *env) {
    uint64_t h = 1469598103934665603ULL;
#define FP_MIX(v) do { h ^= (uint64_t)(v); h *= 1099511628211ULL; } while (0)
    int depth = 0;
    for (Env *e = env; e && depth < 64; e = e->parent, depth++) {
        for (int i = 0; i < e->capacity; i++) {
            if (e->states[i] != 1 || !e->keys[i]) continue;
            for (const unsigned char *p = (const unsigned char *)e->keys[i]; *p; p++)
                FP_MIX(*p);
            BloomValue *v = &e->values[i];
            FP_MIX(v->type);
            if (v->type == VAL_LIST) {
                FP_MIX(v->list.len);
                int lim = v->list.len < 16 ? v->list.len : 16;
                for (int k = 0; k < lim; k++) FP_MIX(v->list.items[k].type);
            } else if (v->type == VAL_MAP) {
                int lim = 0;
                for (int s = 0; s < v->map.cap && lim < 16; s++) {
                    if (v->map.states[s] != 1) continue;
                    lim++;
                    if (v->map.keys[s])
                        for (const unsigned char *p = (const unsigned char *)v->map.keys[s]; *p; p++)
                            FP_MIX(*p);
                    FP_MIX(v->map.vals[s].type);
                }
            }
        }
    }
#undef FP_MIX
    return h ? h : 1;
}

/* A cached loop spec matches when every capture still resolves (through
   the SELF lookup env) to a binding of the compiled type, its container
   guard holds, and inlined-call requirements still resolve. */
static int loop_spec_matches(const SjitSpec *s, Env *lookup_env) {
    if (s->pcount != 0) return 0;
    for (int i = 0; i < s->cap_count; i++) {
        const SjitCap *cp = &s->caps[i];
        Env *env = capenv_of_spec(s, cp->env, lookup_env);
        if (!env) return 0;
        BloomValue *slot = env_get_ptr(env, cp->name);
        if (!slot || (int)slot->type != (int)cp->type) return 0;
        if (!cap_container_ok(cp, slot)) return 0;
    }
    return reqs_ok(s, lookup_env);
}

__attribute__((noinline))
int sjit_loop_call(void *vs, Env *lookup_env, SjitExec *ex) {
    struct SjitSite *site = (struct SjitSite *)vs;
    g_entries++;
    if (!site || site->kind != SJIT_SITE_LOOP || !lookup_env) {
        g_declined++;
        return 0;
    }
    for (int i = 0; i < site->spec_count; i++) {
        if (!loop_spec_matches(&site->specs[i], lookup_env)) continue;
        site->specs[i].stamp = ++site->lru;
        int r = run_spec(&site->specs[i], NULL, lookup_env, ex);
        if (r == 0) { g_deopt++; return 0; }
        return r;
    }
    int have_specs = site->spec_count > 0;
    uint64_t fp = loop_env_fp(lookup_env);
    if (sig_is_bad(site, fp)) {
        if (have_specs) g_deopt++; else g_declined++;
        return 0;
    }
    SjitSpec spec;
    if (!sjit_compile_loop_spec(site, lookup_env, &spec)) {
        mark_bad_sig(site, fp);
        if (have_specs) g_deopt++; else g_declined++;
        return 0;
    }
    g_compiled++;
    int idx = spec_cache_put(site, &spec);
    if (!loop_spec_matches(&site->specs[idx], lookup_env)) {
        mark_bad_sig(site, fp);
        g_deopt++;
        return 0;
    }
    int r = run_spec(&site->specs[idx], NULL, lookup_env, ex);
    if (r == 0) { g_deopt++; return 0; }
    return r;
}

__attribute__((noinline))
int sjit_block_call(void *vs, Env *lookup_env, SjitExec *ex) {
    struct SjitSite *site = (struct SjitSite *)vs;
    g_entries++;
    if (!site || site->kind != SJIT_SITE_TOPBLOCK || !lookup_env) {
        g_declined++;
        return 0;
    }
    for (int i = 0; i < site->spec_count; i++) {
        if (!loop_spec_matches(&site->specs[i], lookup_env)) continue;
        site->specs[i].stamp = ++site->lru;
        int r = run_spec(&site->specs[i], NULL, lookup_env, ex);
        if (r == 0) { g_deopt++; return 0; }
        return r;
    }
    int have_specs = site->spec_count > 0;
    uint64_t fp = loop_env_fp(lookup_env);
    if (sig_is_bad(site, fp)) {
        if (have_specs) g_deopt++; else g_declined++;
        return 0;
    }
    SjitSpec spec;
    if (!sjit_compile_block_spec(site, lookup_env, &spec)) {
        mark_bad_sig(site, fp);
        if (have_specs) g_deopt++; else g_declined++;
        return 0;
    }
    g_compiled++;
    int idx = spec_cache_put(site, &spec);
    if (!loop_spec_matches(&site->specs[idx], lookup_env)) {
        mark_bad_sig(site, fp);
        g_deopt++;
        return 0;
    }
    int r = run_spec(&site->specs[idx], NULL, lookup_env, ex);
    if (r == 0) { g_deopt++; return 0; }
    return r;
}

void sjit_stats(unsigned long *entries, unsigned long *native,
                unsigned long *deopt, unsigned long *errors,
                unsigned long *declined, unsigned long *compiled) {
    if (entries)  *entries  = g_entries;
    if (native)   *native   = g_native;
    if (deopt)    *deopt    = g_deopt;
    if (errors)   *errors   = g_errors;
    if (declined) *declined = g_declined;
    if (compiled) *compiled = g_compiled;
}
