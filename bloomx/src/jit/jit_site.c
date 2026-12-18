/*
 * bloomx/jit/jit_site.c — see jit_site.h.
 *
 * The single op table below drives:
 *   - the AST shape check (which node shapes/operators are in the subset and
 *     whether they may appear in an expression or as a loop-body statement),
 *     used by the site builder for both expressions and whole loops;
 *   - the per-specialization type pass, which rewrites the untyped
 *     [family][subop] tag stream into the typed [family][variant] stream.
 * Codegen (jit_math.c) only consumes the typed stream.
 */

#include "jit_site.h"
#include "jit_config.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Op tables ─────────────────────────────────────────────────────────────── */

enum { JCAT_ARITH = 0, JCAT_CMP, JCAT_UNARY, JCAT_CONV };

typedef struct {
    const char *name;
    uint8_t     category;
    uint8_t     family;
    uint8_t     subop;
} JitOpName;

/* One table for every operator spelling the native subset understands. */
static const JitOpName kJitOpNames[] = {
    { "+",    JCAT_ARITH, JOP_ARITH, JAR_ADD },
    { "-",    JCAT_ARITH, JOP_ARITH, JAR_SUB },
    { "*",    JCAT_ARITH, JOP_ARITH, JAR_MUL },
    { "/",    JCAT_ARITH, JOP_ARITH, JAR_DIV },
    { "%",    JCAT_ARITH, JOP_ARITH, JAR_MOD },
    { "==",   JCAT_CMP,   JOP_CMP,   JCM_EQ },
    { "!=",   JCAT_CMP,   JOP_CMP,   JCM_NE },
    { "<|",   JCAT_CMP,   JOP_CMP,   JCM_LT },
    { "|>",   JCAT_CMP,   JOP_CMP,   JCM_GT },
    { "<=",   JCAT_CMP,   JOP_CMP,   JCM_LE },
    { ">=",   JCAT_CMP,   JOP_CMP,   JCM_GE },
    { "-",    JCAT_UNARY, JOP_UNARY, JUN_NEG },
    { "not",  JCAT_UNARY, JOP_UNARY, JUN_NOT },
    { "int",  JCAT_CONV,  JOP_CONV,  JCV_INT },
    { "float",JCAT_CONV,  JOP_CONV,  JCV_FLOAT },
    { "str",  JCAT_CONV,  JOP_CONV,  JCV_STR },
};

static int opname_lookup(const char *name, int category, uint8_t *family,
                         uint8_t *subop) {
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(kJitOpNames) / sizeof(kJitOpNames[0]); i++) {
        if (kJitOpNames[i].category == category &&
            strcmp(kJitOpNames[i].name, name) == 0) {
            *family = kJitOpNames[i].family;
            *subop  = kJitOpNames[i].subop;
            return 1;
        }
    }
    return 0;
}

/* Family metadata.  `arity` is the number of expression operands (0, 1 or 2);
   `operands_ok` 1 = usable as an expression, `stmt_ok` 1 = usable as a
   loop-body statement.  Structural families (IF/BLOCK/WHILE) validate their
   kid lists in the builder and type pass. */
#define JOPF_EXPR 1u
#define JOPF_STMT 2u

typedef struct {
    uint8_t     arity;
    uint8_t     flags;
    const char *name;
} JitOpInfo;

static const JitOpInfo kJitOpInfo[JOP_FAMILY_COUNT] = {
    [JOP_NONE]     = { 0, 0,              "NONE" },
    [JOP_LIT]      = { 0, JOPF_EXPR,      "LIT" },
    [JOP_VAR]      = { 0, JOPF_EXPR,      "VAR" },
    [JOP_UNARY]    = { 1, JOPF_EXPR,      "UNARY" },
    [JOP_ARITH]    = { 2, JOPF_EXPR,      "ARITH" },
    [JOP_CMP]      = { 2, JOPF_EXPR,      "CMP" },
    [JOP_CONV]     = { 1, JOPF_EXPR,      "CONV" },
    [JOP_INDEX]    = { 1, JOPF_EXPR,      "INDEX" },
    [JOP_ASSIGN]   = { 1, JOPF_STMT,      "ASSIGN" },
    [JOP_BLOCK]    = { 0, JOPF_STMT,      "BLOCK" },
    [JOP_IF]       = { 2, JOPF_STMT,      "IF" },
    [JOP_WHILE]    = { 2, JOPF_STMT,      "WHILE" },
    [JOP_EXPR]     = { 1, JOPF_STMT,      "EXPR" },
    [JOP_BREAK]    = { 0, JOPF_STMT,      "BREAK" },
    [JOP_CONTINUE] = { 0, JOPF_STMT,      "CONTINUE" },
    [JOP_LETX]     = { 1, JOPF_STMT,      "LETX" },
    [JOP_EXIT]     = { 1, JOPF_STMT,      "EXIT" },
};

/* ── Typed-tag helpers ─────────────────────────────────────────────────────── */

int jit_tag_type(uint16_t tag) {
    switch (jit_tag_variant(tag)) {
        case JTV_I64:    return JIT_TY_INT;
        case JTV_F64:    return JIT_TY_FLOAT;
        case JTV_BOOL:
        case JTV_CMP_II:
        case JTV_CMP_FF:
        case JTV_CMP_IF:
        case JTV_CMP_FI:
        case JTV_CMP_BB: return JIT_TY_BOOL;
        case JTV_ERR:    return JIT_TY_ERR;
        case JTV_STR:    return JIT_TY_STR;
        default:         return -1;
    }
}

static uint8_t variant_for_type(int ty) {
    switch (ty) {
        case JIT_TY_INT:   return JTV_I64;
        case JIT_TY_FLOAT: return JTV_F64;
        case JIT_TY_BOOL:  return JTV_BOOL;
        case JIT_TY_ERR:   return JTV_ERR;
        case JIT_TY_STR:   return JTV_STR;
        default:           return 0;
    }
}

/* ── Builder ───────────────────────────────────────────────────────────────── */

typedef struct {
    JitSite     *s;
    JitResolveFn resolve;
    void        *resolve_ctx;
    int          failed;      /* allocation / limit failure (not shape) */
    /* ── JIT loop-body batch, item 4: loop-body `letx` locals ──
       `bind` is the stack of local variable indices currently visible while
       a loop body is built (innermost last); `marks` holds bind_count at
       each lexical scope entry so a block can pop the locals it declared.
       A name reference first searches `bind` from the top (a local shadows
       any outer variable or parameter of the same name), and only then
       falls back to the parameter variable table.  Locals are never passed
       to the env resolver (they have no env slot) and are flagged
       JIT_VAR_LOCAL. */
    int         *bind;
    int          bind_count, bind_cap;
    int         *marks;
    int          mark_count, mark_cap;
} JitBuilder;

static int grow(void **ptr, int *cap, int need, size_t elem) {
    if (need <= *cap) return 1;
    int nc = *cap ? *cap * 2 : 16;
    while (nc < need) nc *= 2;
    void *np = realloc(*ptr, (size_t)nc * elem);
    if (!np) return 0;
    *ptr = np;
    *cap = nc;
    return 1;
}

static int site_add_op(JitBuilder *b, uint8_t family, uint8_t subop,
                       uint16_t a, uint16_t b2, int line, int col) {
    if (b->failed) return -1;
    if (family == JOP_NONE || family >= JOP_FAMILY_COUNT) { b->failed = 1; return -1; }
    if (line < 0 || line > 0xFFFF || col < 0 || col > 0xFFFF) {
        /* Positions must survive as 16-bit values for byte-identical error
           reports; a source that large simply falls back to the VM. */
        b->failed = 1;
        return -1;
    }
    if (!grow((void **)&b->s->ops, &b->s->op_cap, b->s->op_count + 1, sizeof(JitOp))) {
        b->failed = 1;
        return -1;
    }
    if (b->s->op_count >= 0xFFFF) { b->failed = 1; return -1; }
    JitOp *op = &b->s->ops[b->s->op_count];
    op->family = family;
    op->subop  = subop;
    op->a      = a;
    op->b      = b2;
    op->line   = (uint16_t)line;
    op->col    = (uint16_t)col;
    return b->s->op_count++;
}

static int site_add_const(JitBuilder *b, uint64_t bits) {
    if (b->failed) return -1;
    if (b->s->const_count >= 0xFFFE) { b->failed = 1; return -1; }
    if (!grow((void **)&b->s->consts, &b->s->const_cap, b->s->const_count + 1,
              sizeof(uint64_t))) {
        b->failed = 1;
        return -1;
    }
    b->s->consts[b->s->const_count] = bits;
    return b->s->const_count++;
}

static int site_add_kids(JitBuilder *b, const uint16_t *kids, int count) {
    if (b->failed) return -1;
    if (count < 0) { b->failed = 1; return -1; }
    int off = b->s->kid_count;
    if (off + count > 0xFFFF) { b->failed = 1; return -1; }
    if (!grow((void **)&b->s->kids, &b->s->kid_cap, off + count, sizeof(uint16_t))) {
        b->failed = 1;
        return -1;
    }
    for (int i = 0; i < count; i++) b->s->kids[off + i] = kids[i];
    b->s->kid_count = off + count;
    return off;
}

/* Append a variable entry.  Parameter variables (flags == 0) get the env
   slot hint from the resolver; loop-body locals (JIT_VAR_LOCAL, item 4) do
   not exist in the env yet, so they never call it. */
static int site_new_var(JitBuilder *b, const char *name, uint8_t flags) {
    if (b->failed) return -1;
    if (!name) name = "";
    JitSite *s = b->s;
    if (s->var_count >= JIT_MAX_PARAMS) { b->failed = 1; return -1; }
    size_t len = strlen(name) + 1;
    if (s->names_len + (int)len > 0xFFFF) { b->failed = 1; return -1; }
    if (!grow((void **)&s->names, &s->names_cap, s->names_len + (int)len, 1)) {
        b->failed = 1;
        return -1;
    }
    if (!grow((void **)&s->vars, &s->var_cap, s->var_count + 1, sizeof(JitVar))) {
        b->failed = 1;
        return -1;
    }
    int off = s->names_len;
    memcpy(s->names + off, name, len);
    s->names_len += (int)len;

    uint8_t depth = JIT_VAR_NO_HINT, ordinal = JIT_VAR_NO_HINT;
    if (!(flags & JIT_VAR_LOCAL) && b->resolve) {
        if (b->resolve(b->resolve_ctx, name, &depth, &ordinal)) {
            if (depth >= JIT_VAR_NO_HINT || ordinal >= JIT_VAR_NO_HINT)
                depth = ordinal = JIT_VAR_NO_HINT;
        } else {
            depth = ordinal = JIT_VAR_NO_HINT;
        }
    }
    JitVar *v = &s->vars[s->var_count];
    v->name_off = (uint16_t)off;
    v->depth = depth;
    v->ordinal = ordinal;
    v->flags = flags;
    return s->var_count++;
}

/* Parameter variable by name: reuse an existing non-local entry, else add
   one.  (A local with the same name is a different variable.) */
static int site_add_param_var(JitBuilder *b, const char *name) {
    if (b->failed) return -1;
    if (!name) name = "";
    JitSite *s = b->s;
    for (int i = 0; i < s->var_count; i++)
        if (!(s->vars[i].flags & JIT_VAR_LOCAL) &&
            strcmp(s->names + s->vars[i].name_off, name) == 0)
            return i;
    return site_new_var(b, name, 0);
}

/* ── JIT loop-body batch, item 4: loop-body `letx` name scoping ── */

static int builder_push_scope(JitBuilder *b) {
    if (!grow((void **)&b->marks, &b->mark_cap, b->mark_count + 1, sizeof(int))) {
        b->failed = 1;
        return 0;
    }
    b->marks[b->mark_count++] = b->bind_count;
    return 1;
}

static void builder_pop_scope(JitBuilder *b) {
    if (b->mark_count <= 0) return;
    b->bind_count = b->marks[--b->mark_count];
}

/* Innermost local binding of `name` in the current lexical scopes, or -1. */
static int builder_find_local(JitBuilder *b, const char *name) {
    for (int k = b->bind_count - 1; k >= 0; k--) {
        int vi = b->bind[k];
        if (strcmp(jit_site_var_name(b->s, vi), name) == 0) return vi;
    }
    return -1;
}

/* Declare `name` as a new local in the current scope (a fresh frame slot
   even if the name already exists: the newest binding shadows the rest). */
static int site_declare_local(JitBuilder *b, const char *name) {
    int vi = site_new_var(b, name, JIT_VAR_LOCAL);
    if (vi < 0) return -1;
    if (!grow((void **)&b->bind, &b->bind_cap, b->bind_count + 1, sizeof(int))) {
        b->failed = 1;
        return -1;
    }
    b->bind[b->bind_count++] = vi;
    return vi;
}

/* Variable reference inside a site: an in-scope loop-body local wins,
   otherwise it is a parameter variable (env slot). */
static int site_add_var(JitBuilder *b, const char *name) {
    if (b->failed) return -1;
    int lv = builder_find_local(b, name);
    if (lv >= 0) return lv;
    return site_add_param_var(b, name);
}

const char *jit_site_var_name(const JitSite *s, int i) {
    if (!s || i < 0 || i >= s->var_count) return "";
    return s->names + s->vars[i].name_off;
}

int jit_site_var_is_local(const JitSite *s, int i) {
    if (!s || i < 0 || i >= s->var_count) return 0;
    return (s->vars[i].flags & JIT_VAR_LOCAL) != 0;
}

/* ── AST → descriptor ──────────────────────────────────────────────────────── */

static int build_expr(JitBuilder *b, const ASTNode *n);

static int build_arith_or_cmp(JitBuilder *b, const ASTNode *n, int cat,
                              uint8_t *family, uint8_t *subop) {
    const char *op = n->str_val;
    if (!op) return 0;
    if (cat == 0) return opname_lookup(op, JCAT_ARITH, family, subop);
    return opname_lookup(op, JCAT_CMP, family, subop);
}

/* Returns an op index, or -1 when the subtree is outside the subset (shape)
   or the builder failed. */
static int build_expr(JitBuilder *b, const ASTNode *n) {
    if (!n || b->failed) return -1;

    switch (n->type) {
        case NODE_INT_LIT: {
            int ci = site_add_const(b, (uint64_t)n->int_val);
            if (ci < 0) return -1;
            return site_add_op(b, JOP_LIT, JLIT_INT, (uint16_t)ci, 0,
                               n->line, n->col);
        }
        case NODE_FLOAT_LIT: {
            uint64_t bits;
            memcpy(&bits, &n->float_val, sizeof(bits));
            int ci = site_add_const(b, bits);
            if (ci < 0) return -1;
            return site_add_op(b, JOP_LIT, JLIT_FLOAT, (uint16_t)ci, 0,
                               n->line, n->col);
        }
        case NODE_BOOL_LIT:
            return site_add_op(b, JOP_LIT, JLIT_BOOL, n->bool_val ? 1 : 0, 0,
                               n->line, n->col);

        case NODE_IDENTIFIER: {
            int vi = site_add_var(b, n->str_val);
            if (vi < 0) return -1;
            return site_add_op(b, JOP_VAR, 0, (uint16_t)vi, 0, n->line, n->col);
        }

        case NODE_UNARY_OP: {
            uint8_t fam = 0, sub = 0;
            if (n->child_count != 1) return -1;
            if (!opname_lookup(n->str_val, JCAT_UNARY, &fam, &sub)) return -1;
            int c = build_expr(b, n->children[0]);
            if (c < 0) return -1;
            return site_add_op(b, fam, sub, (uint16_t)c, 0, n->line, n->col);
        }

        case NODE_BINARY_OP: {
            uint8_t fam = 0, sub = 0;
            if (n->child_count != 2) return -1;
            if (!build_arith_or_cmp(b, n, 0, &fam, &sub) &&
                !build_arith_or_cmp(b, n, 1, &fam, &sub))
                return -1;
            int l = build_expr(b, n->children[0]);
            if (l < 0) return -1;
            int r = build_expr(b, n->children[1]);
            if (r < 0) return -1;
            return site_add_op(b, fam, sub, (uint16_t)l, (uint16_t)r,
                               n->line, n->col);
        }

        case NODE_CALL: {
            uint8_t fam = 0, sub = 0;
            if (n->child_count != 1) return -1;
            if (!opname_lookup(n->str_val, JCAT_CONV, &fam, &sub)) return -1;
            int c = build_expr(b, n->children[0]);
            if (c < 0) return -1;
            return site_add_op(b, fam, sub, (uint16_t)c, 0, n->line, n->col);
        }

        /* ── JIT loop-body batch, item 3: list indexing ──
           Only the safe read-only shape is accepted: `<list var>[<expr>]`
           where the object is a plain identifier (the VM's OP_GET_INDEX_VAR
           fast path, so the slot is resolved once and the item is looked up
           by index).  The variable must be a list parameter (list_elem 1 or
           2, decided by the loop runner at entry); indexing is checked in
           the type pass, where the element type becomes the op's own type.
           A list variable is never assigned in the native loop body, so the
           storage cannot change underneath the generated code. */
        case NODE_INDEX: {
            if (n->child_count != 2) return -1;
            if (!n->children[0] || n->children[0]->type != NODE_IDENTIFIER)
                return -1;
            int vi = site_add_var(b, n->children[0]->str_val);
            if (vi < 0) return -1;
            int idx = build_expr(b, n->children[1]);
            if (idx < 0) return -1;
            return site_add_op(b, JOP_INDEX, 0, (uint16_t)vi, (uint16_t)idx,
                               n->line, n->col);
        }

        default:
            return -1;
    }
}

static int build_stmt(JitBuilder *b, const ASTNode *n);
static int build_block(JitBuilder *b, const ASTNode *n);

/* ── JIT loop-body batch, item 5: exit in the native loop ──
   `</>` (no argument) and `exit(<expr>)` / `exit()` become JOP_EXIT with
   the code expression in b.  A missing argument is the literal 0, exactly
   what the VM compiles for `</>` and `exit()`.  `exit()` with more than one
   argument is a VM compile error, so the builder simply declines.  The
   type pass accepts only an int-typed code expression; anything else
   declines the loop and the VM raises the exact "exit code must be an
   integer" error. */
static int build_exit_stmt(JitBuilder *b, const ASTNode *n,
                           const ASTNode *arg) {
    int code;
    if (arg) {
        code = build_expr(b, arg);
    } else {
        int ci = site_add_const(b, 0);
        if (ci < 0) return -1;
        code = site_add_op(b, JOP_LIT, JLIT_INT, (uint16_t)ci, 0,
                           n->line, n->col);
    }
    if (code < 0) return -1;
    return site_add_op(b, JOP_EXIT, 0, 0, (uint16_t)code, n->line, n->col);
}

static int build_stmt(JitBuilder *b, const ASTNode *n) {
    if (!n || b->failed) return -1;

    switch (n->type) {
        case NODE_BLOCK:
            return build_block(b, n);

        /* ── JIT loop-body batch, item 2: break / continue ──
           Zero-operand statements; codegen jumps to the loop's done/top
           label.  Only legal inside the loop body (the parser/compiler
           already rejects them outside a loop before a site is built). */
        case NODE_BREAK:
            return site_add_op(b, JOP_BREAK, 0, 0, 0, n->line, n->col);

        case NODE_CONTINUE:
            return site_add_op(b, JOP_CONTINUE, 0, 0, 0, n->line, n->col);

        /* ── JIT loop-body batch, item 5: exit in the native loop ──
           `</>` always exits with code 0; `exit(code)` is the builtin
           call form (0 or 1 argument). */
        case NODE_EXIT:
            return build_exit_stmt(b, n, NULL);

        case NODE_CALL: {
            if (n->str_val && strcmp(n->str_val, "exit") == 0) {
                if (n->child_count > 1) return -1;
                return build_exit_stmt(b, n, n->child_count == 1
                                             ? n->children[0] : NULL);
            }
            int e = build_expr(b, n);
            if (e < 0) return -1;
            return site_add_op(b, JOP_EXPR, 0, (uint16_t)e, 0,
                               n->line, n->col);
        }

        /* ── JIT loop-body batch, item 4: loop-body `letx` ──
           `letx x: expr` declares a native-only local in the current lexical
           scope of the loop body.  The initializer is built first, before the
           local exists, so `letx x: x + 1` reads the outer x exactly like the
           VM (which compiles the value before emitting DEFINE).  The local
           then shadows that name for the rest of the block (and nested
           blocks); the scope mark pops it at the end of the block.  In the
           native loop the binding is just a store into a frame slot, and the
           value never touches the env.  Only loop bodies have these scopes. */
        case NODE_LETX: {
            if (b->s->kind != JIT_SITE_LOOP) return -1;
            if (!n->str_val || n->child_count != 1) return -1;
            int rhs = build_expr(b, n->children[0]);
            if (rhs < 0) return -1;
            int vi = site_declare_local(b, n->str_val);
            if (vi < 0) return -1;
            return site_add_op(b, JOP_LETX, 0, (uint16_t)vi, (uint16_t)rhs,
                               n->line, n->col);
        }

        case NODE_ASSIGN: {
            if (!n->str_val || n->child_count != 1) return -1;
            int vi = site_add_var(b, n->str_val);
            if (vi < 0) return -1;
            int rhs = build_expr(b, n->children[0]);
            if (rhs < 0) return -1;
            return site_add_op(b, JOP_ASSIGN, 0, (uint16_t)vi, (uint16_t)rhs,
                               n->line, n->col);
        }

        case NODE_IF: {
            int nc = n->child_count;
            if (nc < 2) return -1;
            uint16_t roots[64];
            int count = 0;
            if (nc > 64) return -1;
            int i = 0;
            /* Item 4: every branch is its own lexical scope (the VM emits
               PUSH_SCOPE/POP_SCOPE around each if-branch block), so a `letx`
               inside a branch is not visible after the if. */
            for (; i + 1 < nc; i += 2) {
                int c = build_expr(b, n->children[i]);
                if (c < 0) return -1;
                if (!builder_push_scope(b)) return -1;
                int blk = build_block(b, n->children[i + 1]);
                builder_pop_scope(b);
                if (blk < 0) return -1;
                roots[count++] = (uint16_t)c;
                roots[count++] = (uint16_t)blk;
            }
            if (i < nc) {
                if (!builder_push_scope(b)) return -1;
                int blk = build_block(b, n->children[i]);
                builder_pop_scope(b);
                if (blk < 0) return -1;
                roots[count++] = (uint16_t)blk;
            }
            int koff = site_add_kids(b, roots, count);
            if (koff < 0) return -1;
            return site_add_op(b, JOP_IF, 0, (uint16_t)koff, (uint16_t)count,
                               n->line, n->col);
        }

        default: {
            int e = build_expr(b, n);
            if (e < 0) return -1;
            return site_add_op(b, JOP_EXPR, 0, (uint16_t)e, 0, n->line, n->col);
        }
    }
}

static int build_block(JitBuilder *b, const ASTNode *n) {
    if (!n || n->type != NODE_BLOCK) return -1;
    if (n->child_count > 0x7FFF) return -1;
    uint16_t *roots = NULL;
    int count = 0;
    if (n->child_count > 0) {
        roots = (uint16_t *)malloc((size_t)n->child_count * sizeof(uint16_t));
        if (!roots) { b->failed = 1; return -1; }
        for (int i = 0; i < n->child_count; i++) {
            int r = build_stmt(b, n->children[i]);
            if (r < 0) { free(roots); return -1; }
            roots[count++] = (uint16_t)r;
        }
    }
    int koff = site_add_kids(b, roots, count);
    free(roots);
    if (koff < 0) return -1;
    return site_add_op(b, JOP_BLOCK, 0, (uint16_t)koff, (uint16_t)count,
                       n->line, n->col);
}

JitSite *jit_site_build(const ASTNode *node, int kind,
                        JitResolveFn resolve, void *ctx) {
    if (!node) return NULL;
    JitBuilder b;
    memset(&b, 0, sizeof(b));
    b.resolve = resolve;
    b.resolve_ctx = ctx;
    b.s = (JitSite *)calloc(1, sizeof(JitSite));
    if (!b.s) return NULL;
    b.s->kind = (uint8_t)kind;

    int root = -1;
    if (kind == JIT_SITE_LOOP) {
        if (node->type == NODE_LOOP_WHILE && node->child_count == 2) {
            int cond = build_expr(&b, node->children[0]);
            if (cond >= 0) {
                /* Item 4: the loop body is one lexical scope per iteration
                   (the VM pushes a scope around the body), so a `letx` in the
                   body is not visible in the condition. */
                if (!builder_push_scope(&b)) {
                    free(b.bind); free(b.marks);
                    jit_site_free(b.s);
                    return NULL;
                }
                int body = build_block(&b, node->children[1]);
                builder_pop_scope(&b);
                if (body >= 0)
                    root = site_add_op(&b, JOP_WHILE, 0, (uint16_t)cond,
                                       (uint16_t)body, node->line, node->col);
            }
        }
    } else {
        root = build_expr(&b, node);
    }

    free(b.bind);
    free(b.marks);
    if (b.failed || root < 0) {
        jit_site_free(b.s);
        return NULL;
    }
    b.s->root = (uint16_t)root;
    return b.s;
}

void jit_site_free(JitSite *s) {
    if (!s) return;
    free(s->ops);
    free(s->kids);
    free(s->consts);
    free(s->vars);
    free(s->names);
    free(s);
}

/* ── Type pass ─────────────────────────────────────────────────────────────── */

int jit_site_param_index(const JitMathParam *params, int param_count,
                         const char *name) {
    if (!params || !name) return -1;
    for (int i = 0; i < param_count; i++)
        if (params[i].name && strcmp(params[i].name, name) == 0) return i;
    return -1;
}

/* Parameter slot for site variable `vi`.  Loop-site parameter lists are
   aligned with the variable table by index (the runner fills one JitMathParam
   per site variable, locals with a dummy entry), so a loop-body local that
   shadows a parameter name can never be confused with it (item 4).
   Expression sites keep the historical by-name parameter lookup used by
   their callers. */
static int var_param_slot(const JitSite *s, int vi,
                          const JitMathParam *params, int param_count) {
    if (s->kind == JIT_SITE_LOOP)
        return (vi >= 0 && vi < param_count) ? vi : -1;
    return jit_site_param_index(params, param_count, jit_site_var_name(s, vi));
}

/* Type of site variable `vi` for this specialization.  A loop-body local
   (item 4) gets the type recorded from its `letx` initializer by an earlier
   op in this pass (-1 = not initialized yet / unsupported); a parameter gets
   its int/float specialization type.  List parameters are not usable as
   values (only through JOP_INDEX). */
static int var_type(const JitSite *s, int vi, const JitMathParam *params,
                    int param_count, const int *local_ty) {
    if (vi < 0 || vi >= s->var_count) return -1;
    if (jit_site_var_is_local(s, vi)) return local_ty[vi];
    int pi = var_param_slot(s, vi, params, param_count);
    if (pi < 0) return -1;
    if (params[pi].list_elem) return -1;   /* list vars are only indexable */
    if (params[pi].is_float) {
#if !BLOOMX_JIT_FLOAT
        return -1;
#else
        return JIT_TY_FLOAT;
#endif
    }
    return JIT_TY_INT;
}

int jit_site_typecheck(const JitSite *s, const JitMathParam *params,
                       int param_count, uint16_t *tags) {
    if (!s || !tags || param_count < 0 || param_count > JIT_MAX_PARAMS) return 0;

    /* Types of loop-body locals (item 4), recorded when their JOP_LETX op is
       checked; ops are in post-order, so the initializer (and everything a
       later statement could use) is already typed when it is needed. */
    int local_ty[JIT_MAX_PARAMS];
    for (int k = 0; k < JIT_MAX_PARAMS; k++) local_ty[k] = -1;

    for (int i = 0; i < s->op_count; i++) {
        const JitOp *op = &s->ops[i];
        if (op->family == JOP_NONE || op->family >= JOP_FAMILY_COUNT) return 0;
        const JitOpInfo *info = &kJitOpInfo[op->family];
        if (!(info->flags & (JOPF_EXPR | JOPF_STMT))) return 0;

        uint8_t variant = 0;
        switch (op->family) {
            case JOP_LIT:
                if (op->subop == JLIT_INT)       variant = JTV_I64;
                else if (op->subop == JLIT_BOOL) variant = JTV_BOOL;
                else if (op->subop == JLIT_FLOAT) {
#if !BLOOMX_JIT_FLOAT
                    return 0;
#else
                    variant = JTV_F64;
#endif
                } else return 0;
                break;

            case JOP_VAR: {
                int vt = var_type(s, op->a, params, param_count, local_ty);
                if (vt < 0) return 0;
                variant = variant_for_type(vt);
                break;
            }

            /* ── JIT loop-body batch, item 4: loop-body `letx` ──
               The local's type is the initializer's type for this
               specialization and never changes ("type-constant"): a later
               assignment with a different type fails the JOP_ASSIGN check
               below and the loop falls back to the VM, which performs the
               type-changing assignment itself.  An initializer in the ERR
               variant (it raises at runtime) or a string initializer (no
               heap value in the native frame) is not compiled: fallback. */
            case JOP_LETX: {
                if (op->a >= s->var_count || !jit_site_var_is_local(s, op->a))
                    return 0;
                if (local_ty[op->a] != -1) return 0;
                int rt = jit_tag_type(tags[op->b]);
                if (rt != JIT_TY_INT && rt != JIT_TY_FLOAT && rt != JIT_TY_BOOL)
                    return 0;
                local_ty[op->a] = rt;
                variant = variant_for_type(rt);
                break;
            }

            /* ── JIT loop-body batch, item 5: exit in the native loop ──
               Only an int-typed code expression is compiled.  A float,
               bool, comparison or string code declines the whole loop so
               the VM raises the exact "exit code must be an integer" at
               the exit's line/column.  An erroring int expression (e.g.
               `10 / z`) stays I64: its own cold block raises the VM's
               division-by-zero first, exactly like the VM. */
            case JOP_EXIT: {
                int ct = jit_tag_type(tags[op->b]);
                if (ct != JIT_TY_INT) return 0;
                variant = variant_for_type(ct);
                break;
            }

            case JOP_INDEX: {
                /* Item 3: obj must be a list parameter, index any numeric
                   value.  A non-int index is a VM runtime error
                   ("list index must be an integer"), so the op gets the ERR
                   variant and codegen evaluates the index first (its own
                   error, if any, fires) before raising that message.
                   Otherwise the op's type is the list's element type. */
                /* Item 4: a local can shadow a list parameter's name; only
                   a real (non-local) parameter variable is indexable. */
                if (jit_site_var_is_local(s, op->a)) return 0;
                int pi = var_param_slot(s, op->a, params, param_count);
                if (pi < 0) return 0;
                int le = params[pi].list_elem;
                if (le != 1 && le != 2) return 0;
                int it = jit_tag_type(tags[op->b]);
                if (it < 0 || it == JIT_TY_STR) return 0;
                if (it == JIT_TY_ERR || it != JIT_TY_INT) {
                    variant = JTV_ERR;
                } else if (le == 2) {
#if !BLOOMX_JIT_FLOAT
                    return 0;
#else
                    variant = JTV_F64;
#endif
                } else {
                    variant = JTV_I64;
                }
                break;
            }

            case JOP_UNARY: {
                int ct = jit_tag_type(tags[op->a]);
                if (ct < 0 || ct == JIT_TY_STR) return 0;
                if (op->subop == JUN_NOT) {
                    variant = (ct == JIT_TY_ERR) ? JTV_ERR : JTV_BOOL;
                } else if (op->subop == JUN_NEG) {
                    if (ct == JIT_TY_ERR)       variant = JTV_ERR;
                    else if (ct == JIT_TY_BOOL) variant = JTV_ERR;
                    else variant = (ct == JIT_TY_FLOAT) ? JTV_F64 : JTV_I64;
                } else return 0;
                break;
            }

            case JOP_CONV: {
                int ct = jit_tag_type(tags[op->a]);
                if (ct < 0) return 0;
                if (ct == JIT_TY_ERR) { variant = JTV_ERR; break; }
                if (ct != JIT_TY_INT && ct != JIT_TY_FLOAT) return 0;
#if !BLOOMX_JIT_FLOAT
                if (op->subop == JCV_FLOAT || ct == JIT_TY_FLOAT) return 0;
#endif
                if (op->subop == JCV_INT)        variant = JTV_I64;
                else if (op->subop == JCV_FLOAT) variant = JTV_F64;
                else if (op->subop == JCV_STR)   variant = JTV_STR;
                else return 0;
                break;
            }

            case JOP_ARITH: {
                int lt = jit_tag_type(tags[op->a]);
                int rt = jit_tag_type(tags[op->b]);
                if (lt < 0 || rt < 0) return 0;
                if (lt == JIT_TY_STR || rt == JIT_TY_STR) return 0;
                if (lt == JIT_TY_ERR || rt == JIT_TY_ERR) { variant = JTV_ERR; break; }
                if (lt == JIT_TY_BOOL || rt == JIT_TY_BOOL) { variant = JTV_ERR; break; }
                if (op->subop == JAR_MOD) {
                    variant = (lt == JIT_TY_INT && rt == JIT_TY_INT) ? JTV_I64 : JTV_ERR;
                } else if (op->subop >= JAR_ADD && op->subop <= JAR_DIV) {
                    variant = (lt == JIT_TY_FLOAT || rt == JIT_TY_FLOAT) ? JTV_F64 : JTV_I64;
                } else return 0;
                break;
            }

            case JOP_CMP: {
                int lt = jit_tag_type(tags[op->a]);
                int rt = jit_tag_type(tags[op->b]);
                if (lt < 0 || rt < 0) return 0;
                if (lt == JIT_TY_STR || rt == JIT_TY_STR) return 0;
                if (lt == JIT_TY_ERR || rt == JIT_TY_ERR) { variant = JTV_ERR; break; }
                if (lt == JIT_TY_BOOL || rt == JIT_TY_BOOL) {
                    if (lt == JIT_TY_BOOL && rt == JIT_TY_BOOL &&
                        (op->subop == JCM_EQ || op->subop == JCM_NE))
                        variant = JTV_CMP_BB;
                    else
                        variant = JTV_ERR;
                    break;
                }
                if (op->subop < JCM_EQ || op->subop > JCM_GE) return 0;
                if (lt == JIT_TY_INT && rt == JIT_TY_INT)         variant = JTV_CMP_II;
                else if (lt == JIT_TY_FLOAT && rt == JIT_TY_FLOAT) variant = JTV_CMP_FF;
                else if (lt == JIT_TY_INT)                        variant = JTV_CMP_IF;
                else                                              variant = JTV_CMP_FI;
                break;
            }

            case JOP_ASSIGN: {
                /* Item 4: a type-preserving assignment works for both a
                   parameter and a loop-body local (the local keeps its
                   initializer's type). */
                int vt = var_type(s, op->a, params, param_count, local_ty);
                if (vt < 0) return 0;
                int rt = jit_tag_type(tags[op->b]);
                if (rt < 0 || rt != vt) return 0;
                variant = variant_for_type(vt);
                break;
            }

            case JOP_EXPR: {
                int et = jit_tag_type(tags[op->a]);
                if (et < 0 || et == JIT_TY_STR) return 0;
                variant = variant_for_type(et);
                break;
            }

            case JOP_IF: {
                int n = op->b;
                int koff = op->a;
                if (koff < 0 || koff + n > s->kid_count || n < 2) return 0;
                for (int k = 0; k + 1 < n; k += 2) {
                    int ct = jit_tag_type(tags[s->kids[koff + k]]);
                    if (ct < 0 || ct == JIT_TY_STR) return 0;
                }
                break;
            }

            case JOP_WHILE: {
                int ct = jit_tag_type(tags[op->a]);
                if (ct < 0 || ct == JIT_TY_STR) return 0;
                break;
            }

            case JOP_BLOCK:
                if (op->a + op->b > s->kid_count) return 0;
                break;

            case JOP_BREAK:
            case JOP_CONTINUE:
                break;

            default:
                return 0;
        }

        tags[i] = jit_tag(op->family, variant);
    }
    return 1;
}
