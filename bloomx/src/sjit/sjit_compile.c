/* sjit/sjit_compile.c — SJIT Stage 1/3 compiler: typed string and list functions.
 *
 * Pipeline (per function site, per observed argument-type signature):
 *   1. AST -> typed linear IR   (type inference from the guarded signature,
 *                                shape check, constant folding, peepholes)
 *   2. live-interval register allocation (5 callee-saved GPRs, spill slots,
 *      72-byte BloomValue boxes for lists)
 *   3. IR -> x86-64             (sjit_x64.c; SysV ABI; calls to sjit_rt.c)
 *
 * Any shape, type or runtime feature outside the Stage 1 subset makes the
 * compilation decline (return 0): the caller then runs the ordinary VM
 * bytecode, so unsupported code is never refused and never miscompiled.
 */
#include "sjit_internal.h"
#include "sjit_x64.h"
#include "sjit_rt.h"
#include "../error.h"

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── IR ───────────────────────────────────────────────────────────────────── */

enum {
    IR_PARAM, IR_CONST, IR_LOAD, IR_SETLOCAL, IR_RELEASE,
    IR_CAT, IR_CATN, IR_IADD, IR_ISUB, IR_IMUL, IR_IDIV, IR_IMOD,
    IR_ITOF, IR_FADD, IR_FSUB, IR_FMUL, IR_FDIV, IR_INEG, IR_FNEG,
    IR_EQ, IR_NE, IR_LT, IR_GT, IR_LE, IR_GE,
    IR_LEN, IR_NOT, IR_MOV, IR_FROM,
    IR_UPPER, IR_LOWER, IR_TRIM, IR_REPLACE,
    IR_STARTS, IR_ENDS, IR_HAS, IR_INDEX,
    IR_REPEAT, IR_SPLIT, IR_JOIN,
    IR_LIST_NEW, IR_LIST_SET, IR_LIST_GET, IR_LIST_WRITE, IR_STR_GET,
    IR_LIST_PUSH, IR_LIST_POP, IR_LIST_SORT, IR_LIST_FIRST, IR_LIST_LAST,
    IR_LIST_SLICE, IR_LIST_MERGE,
    IR_STR_BYTES, IR_STR_CHAR,
    IR_MAP_NEW, IR_MAP_TMPL, IR_MAP_SET, IR_MAP_GET, IR_MAP_HAS, IR_MAP_DEL,
    IR_MAP_KEYS, IR_MAP_VALS, IR_MAP_MERGE,
    IR_RET, IR_RET_NONE, IR_LABEL, IR_JMP, IR_JZ
};

/* Element/value type tag (ELEM_UNSET, SJIT_MAX_KEYS) lives in
   sjit_internal.h: an untyped list/map starts with ELEM_UNSET; pushing/
   writing/index-assigning a value fixes it; T + T stays T; any conflict
   declines compilation (VM runs it).  For maps it is the scalar value type.
   Maps with more distinct literal keys, or any non-literal key write, stop
   being key-tracked and reads from them decline to the VM. */

static int is_scalar_elem(uint8_t t) {
    return t == VAL_INT || t == VAL_FLOAT || t == VAL_BOOL ||
           t == VAL_STR || t == VAL_NONE;
}

static int is_num_type(uint8_t t) {
    return t == VAL_INT || t == VAL_FLOAT;
}

/* Both lists and maps live in 72-byte stack BloomValue boxes and share the
   same ownership/drop paths. */
static int is_box_type(uint8_t t) {
    return t == VAL_LIST || t == VAL_MAP;
}

enum { LOC_NONE = 0, LOC_REG, LOC_SLOT, LOC_BOX };

#define SJIT_MAX_VREGS  512
#define SJIT_MAX_INS    1024
#define SJIT_MAX_LOCALS 64
#define SJIT_MAX_FRAME  32768  /* worst case SJIT_MAX_VREGS boxes + scratch; avoids silent declines */

typedef struct VReg {
    uint8_t  type;        /* ValueType */
    uint8_t  elem;        /* VAL_LIST/VAL_MAP: element/value ValueType, or ELEM_UNSET */
    uint8_t  elem_locked; /* an unset-elem list/map that has been copied into
                             another local (it may share storage with an alias);
                             fixing its element type in place declines -> VM. */
    uint8_t  map_tracked; /* VAL_MAP: every key ever written/deleted was a
                             string literal and map_keys[] mirrors the runtime
                             key set exactly (definite-key analysis). */
    uint8_t  map_nkeys;
    uint8_t  is_local;
    uint8_t  is_cap;       /* Stage 5c: capture cell (a long-lived local, not
                              visible to lexical name lookup / shadowing) */
    uint8_t  loc;
    uint8_t  is_const;    /* compile-time constant (folded) */
    int      scope;       /* local-name scope id (0 = the function itself;
                             fresh id per inlined callee body, Stage 5a) */
    char     name[48];
    int      def, last_use;
    int      reg;
    int      off;         /* rbp-relative offset of slot/box */
    uint64_t cval;
    int      from_local;  /* temp produced by IR_LOAD of this local, else -1 */
    int      cap_idx;     /* Stage 5c: index into Ctx.caps[], or -1 */
    const char *map_keys[SJIT_MAX_KEYS];  /* interned literal keys (tracked maps) */
} VReg;

typedef struct IrIns {
    uint8_t  op;
    int      a, b, c;     /* vreg operands: a,b inputs; c output/local */
    int      label;
    uint64_t imm;
    int      line, col;
} IrIns;

#define SJIT_MAX_TMPL 64

typedef struct Ctx {
    VReg  vregs[SJIT_MAX_VREGS];
    int   vcount;
    int   locals[SJIT_MAX_LOCALS];
    int   nlocals;
    IrIns ins[SJIT_MAX_INS];
    int   icount;
    int   next_label;
    int   fail;
    int   terminated;
    int   cat_pool[2048];   /* IR_CATN operand vregs */
    int   cat_used;
    BloomValue tmpl[SJIT_MAX_TMPL];  /* compile-time map literal templates */
    int   tmpl_count;
    /* Stage 5a: direct-call inlining */
    Env  *lookup_env;                /* env free names of this function resolve in */
    SjitReq reqs[SJIT_MAX_REQS];     /* inlined-callee entry requirements */
    int   req_count;
    int   scope_cur;                 /* current local-name scope id */
    int   scope_next;                /* next id handed out on inline entry */
    int   scope_parent[256];         /* Polish 4: lexical parent; -1 = isolated */
    int   inline_depth;              /* >0 while compiling an inlined callee body */
    /* Stage 5b: function-valued parameters (inline-cached callee identity).
       A VAL_FUNC parameter has no value local; calls to its name inline the
       observed function body. */
    const ASTNode *root_fn;          /* the caller's own NODE_FUNC */
    int   fn_param_count;
    int   param_local[SJIT_MAX_PARAMS]; /* param vreg, -1 for VAL_FUNC params */
    struct {
        const char *name;            /* interned parameter name */
        int         has;             /* identity recorded */
        const void *body;
        const void *chunk;
        const void *closure_env;     /* observed closure_env (Stage 5c) */
        int         pcount;
    } fn_params[SJIT_MAX_PARAMS];
    /* Stage 5b: `letx f: g` local function aliases (g resolves in lookup_env). */
    struct {
        const char *name;            /* interned alias name */
        const char *env_name;        /* interned env name (also a SjitReq) */
        const void *body;
        const void *chunk;
        int         pcount;
        int         req_idx;         /* index into Ctx.reqs[] for env_name */
        const void *fenv;            /* its closure_env (identity, or NULL) */
    } aliases[SJIT_MAX_ALIASES];
    int   alias_count;
    /* Stage 5c: captured variables (reads/writes through closure envs).
       capenvs[] is the set of env pointers captures resolve in; caps[] is
       the per-binding capture table (one capture cell local each). */
    struct {
        uint8_t     kind;            /* SJIT_CAPENV_* */
        uint8_t     index;           /* parameter or requirement index */
        const void *cenv;            /* compile-time Env* (identity key) */
    } capenvs[SJIT_MAX_CAPENVS];
    int   capenv_count;
    int   cur_capenv;                /* env new free names resolve in, or -1 */
    struct {
        uint8_t     env;             /* index into capenvs[] */
        uint8_t     type;            /* expected ValueType */
        uint8_t     written;         /* assigned / mutated -> export at exit */
        const char *name;            /* interned */
        int         local;           /* capture cell vreg */
        /* Polish 4: entry (pre-body) key snapshot for a captured tracked
           map.  The entry guard requires every pre key to be present; the
           loop body may add keys (shrink-only changes still decline). */
        uint8_t     pre_tracked;
        uint8_t     pre_nkeys;
        const char *pre_keys[SJIT_MAX_KEYS];
    } caps[SJIT_MAX_CAPS];
    int   cap_count;
    /* Stage 6b: whole-loop compile context.  Nested loops are rejected, so
       one break/continue target pair is enough. */
    int   loop_depth;
    int   loop_break_label;
    int   loop_continue_label;
    int   block_mode;         /* Stage 6c: compiling a top-level if block */
} Ctx;

static uint64_t dbl_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static int add_vreg(Ctx *c, uint8_t type, int is_local, const char *name) {
    if (c->vcount >= SJIT_MAX_VREGS) { c->fail = 1; return -1; }
    int id = c->vcount++;
    VReg *v = &c->vregs[id];
    memset(v, 0, sizeof(*v));
    v->type = type;
    v->elem = ELEM_UNSET;
    v->is_local = (uint8_t)(is_local ? 1 : 0);
    v->scope = is_local ? c->scope_cur : 0;
    v->def = 0x3fffffff;
    v->last_use = -1;
    v->loc = LOC_NONE;
    v->from_local = -1;
    v->cap_idx = -1;
    if (name) {
        snprintf(v->name, sizeof(v->name), "%s", name);
    }
    return id;
}

static int emit(Ctx *c, uint8_t op, int a, int b, int cc, int label,
                uint64_t imm, int line, int col) {
    if (c->icount >= SJIT_MAX_INS) { c->fail = 1; return -1; }
    int id = c->icount++;
    IrIns *in = &c->ins[id];
    in->op = op; in->a = a; in->b = b; in->c = cc; in->label = label;
    in->imm = imm; in->line = line; in->col = col;
    return id;
}

static int new_temp(Ctx *c, uint8_t type) {
    return add_vreg(c, type, 0, NULL);
}

static int find_local(Ctx *c, const char *name) {
    if (!name) return -1;
    for (int s = c->scope_cur; s >= 0; s = s == 0 ? -1 : c->scope_parent[s]) {
        for (int i = 0; i < c->vcount; i++) {
            if (c->vregs[i].is_local && !c->vregs[i].is_cap &&
                c->vregs[i].scope == s &&
                strcmp(c->vregs[i].name, name) == 0)
                return i;
        }
    }
    return -1;
}

/* Polish 4: enter a fresh lexical name scope and return the saved scope id
   (pass to leave_scope).  isolate=1 makes outer locals invisible (inlined
   callees); isolate=0 nests inside the current scope (if branches, loops).
   Any existing local-name resolution keeps working through the parent
   chain; branch-local names disappear again when the scope is left. */
static int enter_scope(Ctx *c, int isolate) {
    int saved = c->scope_cur;
    if (c->scope_next + 1 >= (int)(sizeof(c->scope_parent) / sizeof(c->scope_parent[0]))) {
        c->fail = 1;
        return saved;
    }
    int id = ++c->scope_next;
    c->scope_parent[id] = isolate ? -1 : saved;
    c->scope_cur = id;
    return saved;
}

static void leave_scope(Ctx *c, int saved) {
    c->scope_cur = saved;
}

/* ── Definite-key tracking for map locals (Stage 4) ────────────────────────
   A key-tracked map's key set mirrors the literal keys currently in its
   runtime storage: literal seeding, `m["k"] = v` adds, `map.del(m, "k")`
   removes, and at if/elif/else joins the sets are intersected (with the
   pre-if state when there is no else).  Any non-literal key write/delete
   clears tracking, so reads from the map decline to the VM. */


static int map_key_find(const VReg *v, const char *key) {
    if (!v->map_tracked || !key) return -1;
    for (int i = 0; i < v->map_nkeys; i++) {
        if (v->map_keys[i] && strcmp(v->map_keys[i], key) == 0) return i;
    }
    return -1;
}

static int map_vreg_has_key(const VReg *v, const char *key) {
    return map_key_find(v, key) >= 0;
}

static void map_key_add(VReg *v, const char *key) {
    if (!v->map_tracked) return;
    if (!key) { v->map_tracked = 0; v->map_nkeys = 0; return; }
    if (map_key_find(v, key) >= 0) return;
    if (v->map_nkeys >= SJIT_MAX_KEYS) {
        v->map_tracked = 0;
        v->map_nkeys = 0;
        return;
    }
    v->map_keys[v->map_nkeys++] = str_intern(key);
}

static void map_key_remove(VReg *v, const char *key) {
    if (!v->map_tracked || !key) return;
    int i = map_key_find(v, key);
    if (i < 0) return;
    for (int j = i; j < v->map_nkeys - 1; j++)
        v->map_keys[j] = v->map_keys[j + 1];
    v->map_nkeys--;
    v->map_keys[v->map_nkeys] = NULL;
}

static void map_key_untrack(VReg *v) {
    v->map_tracked = 0;
    v->map_nkeys = 0;
}

/* Copy a vreg's tracking state (aliasing a map shares its initial key set;
   COW splits on the first mutation, after which each side updates its own
   set and the other side's set stays accurate for its unchanged storage). */
static void map_key_copy(VReg *dst, const VReg *src) {
    dst->map_tracked = src->map_tracked;
    dst->map_nkeys = src->map_nkeys;
    if (src->map_nkeys > 0)
        memcpy(dst->map_keys, src->map_keys,
               (size_t)src->map_nkeys * sizeof(const char *));
}

/* Constant vreg (folded or literal): emits IR_CONST and marks it constant. */
static int make_const(Ctx *c, uint8_t type, uint64_t val, int line, int col) {
    int t = new_temp(c, type);
    if (t < 0) return -1;
    c->vregs[t].is_const = 1;
    c->vregs[t].cval = val;
    emit(c, IR_CONST, 0, 0, t, 0, val, line, col);
    return t;
}

static int make_const_str(Ctx *c, const char *s, int line, int col) {
    const char *interned = str_intern(s ? s : "");
    return make_const(c, VAL_STR, (uint64_t)(uintptr_t)interned, line, col);
}

static const char *const_str(const Ctx *c, int v) {
    return (const char *)(uintptr_t)c->vregs[v].cval;
}

/* Scalar compile-time constant as a BloomValue (strings point at the
   immortal interned literal; value_clone/value_drop leave those intact). */
static BloomValue const_vreg_value(const VReg *v) {
    BloomValue bv;
    memset(&bv, 0, sizeof(bv));
    bv.type = (ValueType)v->type;
    switch (v->type) {
        case VAL_INT:   bv.i = (long long)v->cval; break;
        case VAL_FLOAT: memcpy(&bv.f, &v->cval, sizeof(bv.f)); break;
        case VAL_BOOL:  bv.b = v->cval ? 1 : 0; break;
        case VAL_STR:   bv.s = (char *)(uintptr_t)v->cval; break;
        default: break;
    }
    return bv;
}

static void drop_ctx_templates(Ctx *c) {
    for (int i = 0; i < c->tmpl_count; i++) {
        value_drop(&c->tmpl[i]);
        memset(&c->tmpl[i], 0, sizeof(c->tmpl[i]));
    }
    c->tmpl_count = 0;
}

/* ── AST -> IR ────────────────────────────────────────────────────────────── */

static int comp_expr(Ctx *c, ASTNode *n);
static int find_local(Ctx *c, const char *name);
static int find_cap_cell(Ctx *c, const char *name);
/* Stage 6d: does this expression's `+` spine mention variable `lv` as a
   bare identifier?  Mirrors the VM's OP_APPEND applicability check (the VM
   appends in place for `s = s + R`), but looks at every leaf of the spine
   so chains like `s = s + a + b` are also declined while the loop stays in
   native concat territory. */
static int cat_mentions_var(Ctx *c, ASTNode *n, int lv) {
    if (!n) return 0;
    if (n->type == NODE_BINARY_OP && n->child_count == 2 &&
        n->str_val && strcmp(n->str_val, "+") == 0)
        return cat_mentions_var(c, n->children[0], lv) ||
               cat_mentions_var(c, n->children[1], lv);
    if (n->type == NODE_IDENTIFIER && n->str_val) {
        if (find_local(c, n->str_val) == lv) return 1;
        int ci = find_cap_cell(c, n->str_val);
        if (ci >= 0 && c->caps[ci].local == lv) return 1;
    }
    return 0;
}

static int comp_stmt(Ctx *c, ASTNode *n, int in_if, int *terminated);
static int comp_block(Ctx *c, ASTNode *blk, int in_if, int *terminated);

static int try_fold_bin(Ctx *c, const char *op, int a, int b, int *out) {
    /* Both operands must be compile-time constants of known types. */
    VReg *va = &c->vregs[a], *vb = &c->vregs[b];
    if (!va->is_const || !vb->is_const) return 0;
    int line = 0, col = 0;
    if (strcmp(op, "+") == 0 && va->type == VAL_STR && vb->type == VAL_STR) {
        const char *sa = const_str(c, a), *sb = const_str(c, b);
        size_t la = strlen(sa), lb = strlen(sb);
        char *tmp = (char *)bx_malloc(la + lb + 1);
        memcpy(tmp, sa, la);
        memcpy(tmp + la, sb, lb);
        tmp[la + lb] = '\0';
        int t = make_const_str(c, tmp, line, col);
        bx_free(tmp);
        *out = t;
        return 1;
    }
    if (va->type == VAL_STR && vb->type == VAL_STR &&
        (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<|") ||
         !strcmp(op, "|>") || !strcmp(op, "<=") || !strcmp(op, ">="))) {
        int cmp = strcmp(const_str(c, a), const_str(c, b));
        int res;
        if (!strcmp(op, "==")) res = (cmp == 0);
        else if (!strcmp(op, "!=")) res = (cmp != 0);
        else if (!strcmp(op, "<|")) res = (cmp < 0);
        else if (!strcmp(op, "|>")) res = (cmp > 0);
        else if (!strcmp(op, "<=")) res = (cmp <= 0);
        else res = (cmp >= 0);
        *out = make_const(c, VAL_BOOL, (uint64_t)res, line, col);
        return 1;
    }
    if ((!strcmp(op, "==") || !strcmp(op, "!=")) &&
        va->type == VAL_BOOL && vb->type == VAL_BOOL) {
        int eq = (va->cval != 0) == (vb->cval != 0);
        *out = make_const(c, VAL_BOOL, (uint64_t)(!strcmp(op, "==") ? eq : !eq),
                          line, col);
        return 1;
    }
    return 0;
}

/* Flatten a chain of string `+` nodes (a + b + c + ...) so it compiles to
   one IR_CATN (one allocation) instead of n-1 nested concatenations.  Only
   plain `+` binary nodes are flattened; operand evaluation order stays
   left-to-right, and every operand is still compiled by comp_expr (so error
   positions and decline rules are unchanged). */
static int cat_chain_count(ASTNode *n) {
    if (!n || n->type != NODE_BINARY_OP || n->child_count != 2 ||
        !n->str_val || strcmp(n->str_val, "+") != 0)
        return 1;
    int l = cat_chain_count(n->children[0]);
    int r = cat_chain_count(n->children[1]);
    if (l < 0 || r < 0 || l + r > 8) return -1;
    return l + r;
}

static int cat_chain_collect(ASTNode *n, ASTNode **leaves, int pos, int max) {
    if (n->type == NODE_BINARY_OP && n->child_count == 2 &&
        n->str_val && strcmp(n->str_val, "+") == 0) {
        pos = cat_chain_collect(n->children[0], leaves, pos, max);
        if (pos < 0) return -1;
        return cat_chain_collect(n->children[1], leaves, pos, max);
    }
    if (pos >= max) return -1;
    leaves[pos] = n;
    return pos + 1;
}

/* Polish 4: promote an int vreg to a float vreg (IR_ITOF); a float operand
   passes through unchanged.  Used for mixed int/float arithmetic. */
static int to_float_v(Ctx *c, int v, int line, int col) {
    uint8_t t = c->vregs[v].type;
    if (t == VAL_FLOAT) return v;
    if (t != VAL_INT) { c->fail = 1; return -1; }
    int out = new_temp(c, VAL_FLOAT);
    if (out < 0) return -1;
    if (emit(c, IR_ITOF, v, -1, out, 0, 0, line, col) < 0) return -1;
    return out;
}

static int comp_cat_chain(Ctx *c, ASTNode *n, int nleaf) {
    ASTNode *leaves[8];
    if (cat_chain_collect(n, leaves, 0, 8) != nleaf) { c->fail = 1; return -1; }
    int ops[8];
    for (int i = 0; i < nleaf; i++) {
        int v = comp_expr(c, leaves[i]);
        if (v < 0) return -1;
        ops[i] = v;
    }
    /* Stage 6b / Polish 4: `a + b` with numeric operands is numeric
       addition, not string concatenation (the two-leaf cat chain sees every
       `+`).  int+int stays integer (overflow-checked); float/mixed promotes
       both sides to double and produces a float. */
    if (nleaf == 2 && (c->vregs[ops[0]].type != VAL_STR ||
                       c->vregs[ops[1]].type != VAL_STR)) {
        uint8_t t0 = c->vregs[ops[0]].type, t1 = c->vregs[ops[1]].type;
        if (t0 == VAL_INT && t1 == VAL_INT) {
            int t = new_temp(c, VAL_INT);
            if (t < 0) return -1;
            if (emit(c, IR_IADD, ops[0], ops[1], t, 0, 0, n->line, n->col) < 0)
                return -1;
            return t;
        }
        if (is_num_type(t0) && is_num_type(t1)) {
            int fa = to_float_v(c, ops[0], n->line, n->col);
            if (fa < 0) return -1;
            int fb = to_float_v(c, ops[1], n->line, n->col);
            if (fb < 0) return -1;
            int t = new_temp(c, VAL_FLOAT);
            if (t < 0) return -1;
            if (emit(c, IR_FADD, fa, fb, t, 0, 0, n->line, n->col) < 0)
                return -1;
            return t;
        }
        c->fail = 1; return -1;
    }
    for (int i = 0; i < nleaf; i++) {
        if (c->vregs[ops[i]].type != VAL_STR) { c->fail = 1; return -1; }
    }
    /* all literal operands: fold to a single compile-time constant, the same
       result nested folding produced before. */
    int all_const = 1;
    for (int i = 0; i < nleaf; i++)
        if (!c->vregs[ops[i]].is_const) { all_const = 0; break; }
    if (all_const) {
        size_t total = 0;
        for (int i = 0; i < nleaf; i++) total += strlen(const_str(c, ops[i]));
        char *tmp = (char *)bx_malloc(total + 1);
        char *p = tmp;
        for (int i = 0; i < nleaf; i++) {
            const char *cs = const_str(c, ops[i]);
            size_t l = strlen(cs);
            memcpy(p, cs, l);
            p += l;
        }
        *p = '\0';
        int t = make_const_str(c, tmp, n->line, n->col);
        bx_free(tmp);
        return t;
    }
    if (c->cat_used + nleaf > (int)(sizeof(c->cat_pool) / sizeof(c->cat_pool[0]))) {
        c->fail = 1;
        return -1;
    }
    int t = new_temp(c, VAL_STR);
    if (t < 0) return -1;
    int start = c->cat_used;
    for (int i = 0; i < nleaf; i++) c->cat_pool[c->cat_used++] = ops[i];
    if (emit(c, IR_CATN, start, nleaf, t, 0, 0, n->line, n->col) < 0) return -1;
    return t;
}

/* Polish 2: short-circuit `and`/`or` over boolean operands.  Both sides and
   the result are VAL_BOOL (the IR's condition values are 0/1), so the result
   is exactly the deciding operand.  The left side is evaluated first; the
   right side's IR is emitted on the branch that only runs when the left side
   does not decide (`and`: left true; `or`: left false).  IR_MOV places the
   chosen value in the result temp.  Non-bool or always-erroring operands
   decline the site to the VM (c->fail). */
static int comp_logic(Ctx *c, ASTNode *n, int is_and) {
    if (n->child_count != 2) { c->fail = 1; return -1; }
    int a = comp_expr(c, n->children[0]);
    if (a < 0) return -1;
    if (c->vregs[a].type != VAL_BOOL) { c->fail = 1; return -1; }
    int r = new_temp(c, VAL_BOOL);
    if (r < 0) return -1;
    int skip = c->next_label++;
    int end = c->next_label++;
    if (is_and) {
        /* left false -> result is left (false); else evaluate right. */
        if (emit(c, IR_JZ, a, 0, 0, skip, 0, n->line, n->col) < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[b].type != VAL_BOOL) { c->fail = 1; return -1; }
        if (emit(c, IR_MOV, b, 0, r, 0, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_JMP, 0, 0, 0, end, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_LABEL, 0, 0, 0, skip, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_MOV, a, 0, r, 0, 0, n->line, n->col) < 0) return -1;
    } else {
        /* left true -> result is left (true); else evaluate right. */
        if (emit(c, IR_JZ, a, 0, 0, skip, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_MOV, a, 0, r, 0, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_JMP, 0, 0, 0, end, 0, n->line, n->col) < 0) return -1;
        if (emit(c, IR_LABEL, 0, 0, 0, skip, 0, n->line, n->col) < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[b].type != VAL_BOOL) { c->fail = 1; return -1; }
        if (emit(c, IR_MOV, b, 0, r, 0, 0, n->line, n->col) < 0) return -1;
    }
    if (emit(c, IR_LABEL, 0, 0, 0, end, 0, n->line, n->col) < 0) return -1;
    return r;
}

static int comp_binary(Ctx *c, ASTNode *n) {
    const char *op = n->str_val ? n->str_val : "";
    if (n->child_count != 2) { c->fail = 1; return -1; }
    if (strcmp(op, "and") == 0 || strcmp(op, "or") == 0)
        return comp_logic(c, n, strcmp(op, "and") == 0);
    if (strcmp(op, "+") == 0) {
        int nleaf = cat_chain_count(n);
        if (nleaf >= 2) return comp_cat_chain(c, n, nleaf);
    }
    int a = comp_expr(c, n->children[0]);
    if (a < 0) return -1;
    int b = comp_expr(c, n->children[1]);
    if (b < 0) return -1;
    uint8_t ta = c->vregs[a].type, tb = c->vregs[b].type;

    int folded = -1;
    if (!c->fail && strcmp(op, "+") != 0 && !strcmp(op, "==")) { /* unreachable */ }
    /* fold first so literal-only expressions never need a runtime op */
    if (!c->fail && (ta == VAL_STR && tb == VAL_STR) &&
        (strcmp(op, "+") == 0 || strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
         strcmp(op, "<|") == 0 || strcmp(op, "|>") == 0 ||
         strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0)) {
        if (try_fold_bin(c, op, a, b, &folded)) {
            /* Peephole: constants consume no runtime temporaries; release the
               constant vregs logically (they own nothing). */
            return folded;
        }
    }
    if (!c->fail && (ta == VAL_BOOL && tb == VAL_BOOL) &&
        (!strcmp(op, "==") || !strcmp(op, "!="))) {
        if (try_fold_bin(c, op, a, b, &folded)) return folded;
    }

    int t;
    if (strcmp(op, "+") == 0 && ta == VAL_STR && tb == VAL_STR) {
        t = new_temp(c, VAL_STR);
        emit(c, IR_CAT, a, b, t, 0, 0, n->line, n->col);
    } else if (ta == VAL_STR && tb == VAL_STR &&
               (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<|") ||
                !strcmp(op, "|>") || !strcmp(op, "<=") || !strcmp(op, ">="))) {
        uint8_t irop = !strcmp(op, "==") ? IR_EQ : !strcmp(op, "!=") ? IR_NE :
               !strcmp(op, "<|") ? IR_LT : !strcmp(op, "|>") ? IR_GT :
               !strcmp(op, "<=") ? IR_LE : IR_GE;
        t = new_temp(c, VAL_BOOL);
        emit(c, irop, a, b, t, 0, 0, n->line, n->col);
    } else if (is_num_type(ta) && is_num_type(tb) &&
               (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") ||
                !strcmp(op, "/") || !strcmp(op, "%"))) {
        /* Polish 4: int arithmetic (overflow/zero checked at runtime) or
           float/mixed arithmetic via doubles.  `%` requires integers; a
           statically-float operand would always raise in the VM, so the
           site simply declines and lets the VM produce the exact error. */
        int is_int = (ta == VAL_INT && tb == VAL_INT);
        if (!is_int && !strcmp(op, "%")) { c->fail = 1; return -1; }
        int aa = a, bb = b;
        if (!is_int) {
            aa = to_float_v(c, a, n->line, n->col);
            if (aa < 0) return -1;
            bb = to_float_v(c, b, n->line, n->col);
            if (bb < 0) return -1;
            t = new_temp(c, VAL_FLOAT);
        } else {
            t = new_temp(c, VAL_INT);
        }
        if (t < 0) return -1;
        uint8_t irop;
        if (is_int) {
            irop = !strcmp(op, "+") ? IR_IADD : !strcmp(op, "-") ? IR_ISUB :
                   !strcmp(op, "*") ? IR_IMUL : !strcmp(op, "/") ? IR_IDIV :
                                      IR_IMOD;
        } else {
            irop = !strcmp(op, "+") ? IR_FADD : !strcmp(op, "-") ? IR_FSUB :
                   !strcmp(op, "*") ? IR_FMUL : IR_FDIV;
        }
        emit(c, irop, aa, bb, t, 0, 0, n->line, n->col);
    } else if (ta == VAL_BOOL && tb == VAL_BOOL &&
               (!strcmp(op, "==") || !strcmp(op, "!="))) {
        t = new_temp(c, VAL_BOOL);
        emit(c, !strcmp(op, "==") ? IR_EQ : IR_NE, a, b, t, 0, 0, n->line, n->col);
    } else if (is_num_type(ta) && is_num_type(tb) &&
               (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<|") ||
                !strcmp(op, "|>") || !strcmp(op, "<=") || !strcmp(op, ">="))) {
        /* Comparable as int/int, float/float or mixed (codegen picks the
           exact int, SSE double or runtime mixed comparator by operand type). */
        uint8_t irop = !strcmp(op, "==") ? IR_EQ : !strcmp(op, "!=") ? IR_NE :
                       !strcmp(op, "<|") ? IR_LT : !strcmp(op, "|>") ? IR_GT :
                       !strcmp(op, "<=") ? IR_LE : IR_GE;
        t = new_temp(c, VAL_BOOL);
        emit(c, irop, a, b, t, 0, 0, n->line, n->col);
    } else {
        c->fail = 1;   /* unsupported operand types/operator -> decline */
        return -1;
    }
    if (t < 0) return -1;
    return t;
}

/* ── Stage 5a: inline direct calls to known pure leaf functions ────────────
   A `f(args)` call whose name is a plain identifier (no '.', not a VM
   special form / builtin, not a local of the caller) is resolved in the
   caller's lookup env at specialization compile time.  Only a function with
   a chunk, exact arity, no defaults and a pure leaf body (identifiers are
   its own parameters/body letx locals only; one `<~ expr`, the last body
   statement; no user calls inside the body) is inlined: the callee body is
   compiled into the caller's IR under a fresh name scope, with every
   instruction carrying the callee AST's own line/column.  The callee's
   binding is recorded as an entry requirement and re-validated on every
   native entry (sjit_func_call); any mismatch deopts the whole caller.
   Everything else declines the whole caller to the VM. */

/* Same set as sjit.c's shape_vm_builtin_name: calls the VM compiler always
   resolves as builtins/special forms, never through the env. */
static int is_vm_special_call_name(const char *name) {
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

static int inline_ast_returns(const ASTNode *n) {
    if (!n) return 0;
    int cnt = (n->type == NODE_RETURN) ? 1 : 0;
    for (int i = 0; i < n->child_count; i++)
        cnt += inline_ast_returns(n->children[i]);
    return cnt;
}

/* Validate a candidate inlined callee: chunk present, exact arity, no
   defaults, distinct non-empty parameter names, one block body whose last
   statement is the only `<~ expr` return.  Returns 0 if it must decline. */
static int callee_shape_ok(const ASTNode *fn, const void *chunk,
                           int pcount, int argc) {
    if (!chunk || argc < 0 || argc > SJIT_MAX_PARAMS) return 0;
    if (!fn || fn->type != NODE_FUNC || fn->child_count != 1) return 0;
    if (pcount != argc || fn->param_count != argc) return 0;
    if (fn->param_count > 0 && !fn->param_names) return 0;
    if (fn->param_defaults) {
        for (int i = 0; i < fn->param_count; i++)
            if (fn->param_defaults[i]) return 0;
    }
    for (int i = 0; i < fn->param_count; i++) {
        if (!fn->param_names[i] || !fn->param_names[i][0]) return 0;
        for (int j = 0; j < i; j++)
            if (strcmp(fn->param_names[i], fn->param_names[j]) == 0) return 0;
    }
    const ASTNode *body = fn->children[0];
    if (!body || body->type != NODE_BLOCK || body->child_count < 1) return 0;
    const ASTNode *retn = body->children[body->child_count - 1];
    if (!retn || retn->type != NODE_RETURN || retn->child_count != 1) return 0;
    return inline_ast_returns(body) == 1;
}

/* Record (or reuse) the entry requirement for a direct-name / alias callee:
   `name` must still resolve in the caller's lookup env to the same function
   value (body/chunk/closure_env/arity identity) on every native entry.
   Returns the requirement index, or -1 when the budget is exhausted or the
   name is already required with a different identity. */
static int req_record(Ctx *c, const char *name, const void *body,
                      const void *chunk, int pcount, const void *fenv) {
    if (!name || !body || !chunk) return -1;
    for (int i = 0; i < c->req_count; i++) {
        if (strcmp(c->reqs[i].name, name) == 0) {
            if (c->reqs[i].body == body && c->reqs[i].chunk == chunk &&
                c->reqs[i].pcount == pcount && c->reqs[i].fenv == fenv)
                return i;
            return -1;
        }
    }
    if (c->req_count >= SJIT_MAX_REQS) return -1;
    int ri = c->req_count++;
    SjitReq *r = &c->reqs[ri];
    r->name = str_intern(name);
    r->body = body;
    r->chunk = chunk;
    r->fenv = fenv;
    r->pcount = pcount;
    return ri;
}

static int find_fn_param(Ctx *c, const char *name) {
    if (!name) return -1;
    for (int i = 0; i < c->fn_param_count; i++)
        if (c->fn_params[i].name && strcmp(c->fn_params[i].name, name) == 0)
            return i;
    return -1;
}

static int find_alias(const Ctx *c, const char *name) {
    if (!name) return -1;
    for (int i = 0; i < c->alias_count; i++)
        if (c->aliases[i].name && strcmp(c->aliases[i].name, name) == 0)
            return i;
    return -1;
}

/* ── Stage 5c: captured variables ──────────────────────────────────────────
   A capture env is identified by its compile-time Env pointer (identity
   key).  SELF envs are validated by the runtime as the lookup env passed
   on entry, PARAM envs are the closure_env of a function-valued parameter
   (compared pointer-wise by guard_ok), REQ envs are the closure_env of a
   required function binding (compared pointer-wise by reqs_ok).  All three
   runtime pointers equal the compile-time pointer once those checks pass,
   so one dedup key (cenv) is enough. */

static int capenv_get(Ctx *c, uint8_t kind, int index, const void *cenv) {
    if (!cenv) return -1;
    for (int i = 0; i < c->capenv_count; i++)
        if (c->capenvs[i].cenv == cenv) return i;
    if (c->capenv_count >= SJIT_MAX_CAPENVS) return -1;
    int ei = c->capenv_count++;
    c->capenvs[ei].kind = kind;
    c->capenvs[ei].index = (uint8_t)index;
    c->capenvs[ei].cenv = cenv;
    return ei;
}

static int find_cap_cell(Ctx *c, const char *name) {
    if (!name || c->cur_capenv < 0) return -1;
    for (int i = 0; i < c->cap_count; i++)
        if (c->caps[i].env == (uint8_t)c->cur_capenv &&
            strcmp(c->caps[i].name, name) == 0)
            return i;
    return -1;
}

/* Stage 6b: initialise a loop-captured list/map's static element and key
   knowledge from the live container.  The compiled spec records the same
   facts as an entry guard, so a later VM mutation that breaks them deopts
   before native code runs.  Mixed/untypeable contents leave typed element
   operations declined (len / has / keys still work). */
static void cap_infer_container(VReg *vr, const BloomValue *slot) {
    if (slot->type == VAL_LIST) {
        int ok = 1;
        uint8_t common = ELEM_UNSET;
        for (int i = 0; i < slot->list.len; i++) {
            uint8_t t = (uint8_t)slot->list.items[i].type;
            if (!is_scalar_elem(t)) { ok = 0; break; }
            if (common == ELEM_UNSET) common = t;
            else if (common != t) { ok = 0; break; }
        }
        vr->elem = ok ? common : ELEM_UNSET;
        vr->elem_locked = ok ? 0 : 1;
        return;
    }
    if (slot->type == VAL_MAP) {
        int ok = 1;
        uint8_t common = ELEM_UNSET;
        vr->map_tracked = 1;
        vr->map_nkeys = 0;
        for (int s = 0; s < slot->map.cap; s++) {
            if (slot->map.states[s] != 1) continue;
            const char *k = slot->map.keys[s];
            if (!k) { ok = 0; continue; }
            map_key_add(vr, k);
            uint8_t t = (uint8_t)slot->map.vals[s].type;
            if (!is_scalar_elem(t)) { ok = 0; continue; }
            if (common == ELEM_UNSET) common = t;
            else if (common != t) ok = 0;
        }
        vr->elem = ok ? common : ELEM_UNSET;
        vr->elem_locked = ok ? 0 : 1;
    }
}

/* Resolve `name` as a captured binding of the current capture env and return
   its capture-cell local (creating the cell on first use).  Only plain data
   types are capturable; function values, none, missing names and exhausted
   budgets return -1 (the whole function declines to the VM). */
static int resolve_cap(Ctx *c, const char *name) {
    if (!name || !name[0] || c->cur_capenv < 0) return -1;
    int ci = find_cap_cell(c, name);
    if (ci >= 0) return c->caps[ci].local;
    if (c->cap_count >= SJIT_MAX_CAPS || c->nlocals >= SJIT_MAX_LOCALS) return -1;
    Env *env = (Env *)c->capenvs[c->cur_capenv].cenv;
    if (!env) return -1;
    BloomValue *slot = env_get_ptr(env, name);
    if (!slot) return -1;
    uint8_t t = (uint8_t)slot->type;
    if (t != VAL_STR && t != VAL_INT && t != VAL_FLOAT && t != VAL_BOOL &&
        t != VAL_LIST && t != VAL_MAP) return -1;
    int lv = add_vreg(c, t, 1, name);
    if (lv < 0) return -1;
    VReg *vr = &c->vregs[lv];
    vr->is_cap = 1;
    vr->scope = -1;             /* never found by lexical lookups */
    if (t == VAL_LIST || t == VAL_MAP) {
        if (c->loop_depth > 0 || c->block_mode) {
            cap_infer_container(vr, slot);
        } else {
            vr->elem = ELEM_UNSET;  /* element type unknown at compile time */
            vr->elem_locked = 1;    /* typed element/key operations decline */
        }
    }
    int ci2 = c->cap_count++;
    c->caps[ci2].env = (uint8_t)c->cur_capenv;
    c->caps[ci2].type = t;
    c->caps[ci2].written = 0;
    c->caps[ci2].name = str_intern(name);
    c->caps[ci2].local = lv;
    c->caps[ci2].pre_tracked = 0;
    c->caps[ci2].pre_nkeys = 0;
    if (t == VAL_MAP && vr->map_tracked) {
        c->caps[ci2].pre_tracked = 1;
        c->caps[ci2].pre_nkeys = vr->map_nkeys;
        for (int k = 0; k < vr->map_nkeys; k++)
            c->caps[ci2].pre_keys[k] = vr->map_keys[k];
    }
    vr->cap_idx = ci2;
    c->locals[c->nlocals++] = lv;
    return lv;
}

static void cap_mark_written(Ctx *c, int lv) {
    if (lv >= 0 && c->vregs[lv].is_cap && c->vregs[lv].cap_idx >= 0)
        c->caps[c->vregs[lv].cap_idx].written = 1;
}

/* Resolve a data variable in the current scope: a local of this scope, else
   a captured binding of the current closure env.  Function-valued
   parameters/aliases used as values are never data (declined). */
static int resolve_var(Ctx *c, const char *name) {
    int lv = find_local(c, name);
    if (lv >= 0) return lv;
    if (find_fn_param(c, name) >= 0 || find_alias(c, name) >= 0) return -1;
    return resolve_cap(c, name);
}

/* Does any node in the caller's AST assign to or (re)declare `name`?  A
   `letx f: g` alias captures g's value at the letx; if the caller also
   mutates or redeclares g, an inlined `f(args)` would otherwise read the
   entry-time g instead of the captured value, so the caller declines. */
static int ast_touches_name(const ASTNode *n, const char *name) {
    if (!n || !name) return 0;
    if ((n->type == NODE_ASSIGN || n->type == NODE_LETX) &&
        n->str_val && strcmp(n->str_val, name) == 0) return 1;
    if (n->type == NODE_INDEX_ASSIGN && n->child_count >= 1 &&
        n->children[0] && n->children[0]->type == NODE_IDENTIFIER &&
        n->children[0]->str_val &&
        strcmp(n->children[0]->str_val, name) == 0) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (ast_touches_name(n->children[i], name)) return 1;
    return 0;
}

/* Compile the inlined body of a validated callee.  Returns the vreg holding
   the call's result on success, -1 after setting c->fail. */
static int inline_bind_and_compile(Ctx *c, ASTNode *n, const ASTNode *fn,
                                   int argc, int callee_capenv) {
    const ASTNode *body = fn->children[0];
    const ASTNode *retn = body->children[body->child_count - 1];

    /* Arguments: evaluated as values in the caller's scope, left to right
       (same order as the VM's OP_GET + argument evaluation). */
    int argv[SJIT_MAX_PARAMS];
    for (int i = 0; i < argc; i++) {
        int av = comp_expr(c, n->children[i]);
        if (av < 0) { c->fail = 1; return -1; }
        argv[i] = av;
    }

    /* Fresh callee name scope: caller locals are invisible to the callee.
       Stage 5c: the callee's free names resolve in its own closure env
       (callee_capenv), not in the caller's. */
    int saved_scope = c->scope_cur;
    int saved_capenv = c->cur_capenv;
    (void)enter_scope(c, 1);   /* caller locals invisible to the callee */
    c->cur_capenv = callee_capenv;
    c->inline_depth++;

    /* Bind parameters to fresh callee locals (value semantics: strings move
       an owned reference, lists/maps share via refcount and COW on mutation,
       scalars copy by value — the same ownership transfer as `letx`). */
    for (int i = 0; i < argc; i++) {
        int av = argv[i];
        uint8_t at = c->vregs[av].type;
        int lv = add_vreg(c, at, 1, fn->param_names[i]);
        if (lv < 0) { c->fail = 1; c->inline_depth--; c->scope_cur = saved_scope; c->cur_capenv = saved_capenv; return -1; }
        c->vregs[lv].elem = c->vregs[av].elem;
        if (at == VAL_LIST && c->vregs[av].elem == ELEM_UNSET &&
            c->vregs[av].from_local >= 0) {
            c->vregs[lv].elem_locked = 1;
            c->vregs[c->vregs[av].from_local].elem_locked = 1;
        }
        if (at == VAL_MAP) {
            map_key_copy(&c->vregs[lv], &c->vregs[av]);
            if (c->vregs[av].elem == ELEM_UNSET &&
                c->vregs[av].from_local >= 0) {
                c->vregs[lv].elem_locked = 1;
                c->vregs[c->vregs[av].from_local].elem_locked = 1;
            }
        }
        if (c->nlocals >= SJIT_MAX_LOCALS) {
            c->fail = 1; c->inline_depth--; c->scope_cur = saved_scope; c->cur_capenv = saved_capenv; return -1;
        }
        c->locals[c->nlocals++] = lv;
        if (emit(c, IR_SETLOCAL, av, 0, lv, 0, 0, n->line, n->col) < 0) {
            c->fail = 1; c->inline_depth--; c->scope_cur = saved_scope; c->cur_capenv = saved_capenv; return -1;
        }
    }

    /* Body: straight-line statements (ifs without returns are fine; the VM
       compiler's own subset rules apply), then the final `<~ expr` produces
       the call's result value. */
    int term = 0;
    for (int i = 0; i < body->child_count - 1; i++) {
        if (term || !comp_stmt(c, body->children[i], 0, &term)) {
            c->fail = 1; c->inline_depth--; c->scope_cur = saved_scope; c->cur_capenv = saved_capenv; return -1;
        }
    }
    int rv = -1;
    if (!term && !c->fail) rv = comp_expr(c, retn->children[0]);
    if (c->fail || rv < 0) {
        c->fail = 1; c->inline_depth--; c->scope_cur = saved_scope; c->cur_capenv = saved_capenv; return -1;
    }

    c->inline_depth--;
    c->scope_cur = saved_scope;
    c->cur_capenv = saved_capenv;
    return rv;
}

/* Stage 5a: direct call `f(args)` to a function binding in the caller's
   lookup env.  Returns the call-result vreg, or -1 after setting c->fail. */
static int comp_inline_call(Ctx *c, ASTNode *n, const char *name, int argc) {
    if (!c->lookup_env || !name || argc < 0 || argc > SJIT_MAX_PARAMS) {
        c->fail = 1; return -1;
    }
    if (c->inline_depth > 0) { c->fail = 1; return -1; }   /* no nested expansion */
    BloomValue *slot = env_get_ptr(c->lookup_env, name);
    if (!slot || slot->type != VAL_FUNC) { c->fail = 1; return -1; }
    const ASTNode *fn = slot->func.body;
    const void *chunk = (const void *)slot->func.chunk;
    if (!callee_shape_ok(fn, chunk, slot->func.pcount, argc)) {
        c->fail = 1; return -1;
    }
    const void *fenv = (const void *)slot->func.closure_env;
    int ri = req_record(c, name, (const void *)fn, chunk, argc, fenv);
    if (ri < 0) { c->fail = 1; return -1; }
    int ce = -1;
    if (fenv) {
        ce = capenv_get(c, SJIT_CAPENV_REQ, ri, fenv);
        if (ce < 0) { c->fail = 1; return -1; }
    }
    return inline_bind_and_compile(c, n, fn, argc, ce);
}

/* Stage 5b: call through a function-valued parameter.  The callee identity
   was observed when this specialization was compiled and is checked against
   the live argument by the entry guard, so there is no env requirement. */
static int comp_inline_param_call(Ctx *c, ASTNode *n, int fpi, int argc) {
    if (c->inline_depth > 0 || fpi < 0 || fpi >= c->fn_param_count ||
        !c->fn_params[fpi].has) {
        c->fail = 1; return -1;
    }
    const ASTNode *fn = (const ASTNode *)c->fn_params[fpi].body;
    const void *chunk = c->fn_params[fpi].chunk;
    if (!callee_shape_ok(fn, chunk, c->fn_params[fpi].pcount, argc)) {
        c->fail = 1; return -1;
    }
    const void *fenv = c->fn_params[fpi].closure_env;
    int ce = -1;
    if (fenv) {
        ce = capenv_get(c, SJIT_CAPENV_PARAM, fpi, fenv);
        if (ce < 0) { c->fail = 1; return -1; }
    }
    return inline_bind_and_compile(c, n, fn, argc, ce);
}

/* Stage 5b: call through a `letx f: g` local function alias.  The g binding
   requirement was recorded at the letx declaration. */
static int comp_inline_alias_call(Ctx *c, ASTNode *n, int ai, int argc) {
    if (c->inline_depth > 0 || ai < 0 || ai >= c->alias_count) {
        c->fail = 1; return -1;
    }
    const ASTNode *fn = (const ASTNode *)c->aliases[ai].body;
    const void *chunk = c->aliases[ai].chunk;
    if (!callee_shape_ok(fn, chunk, c->aliases[ai].pcount, argc)) {
        c->fail = 1; return -1;
    }
    const void *fenv = c->aliases[ai].fenv;
    int ce = -1;
    if (fenv) {
        ce = capenv_get(c, SJIT_CAPENV_REQ, c->aliases[ai].req_idx, fenv);
        if (ce < 0) { c->fail = 1; return -1; }
    }
    return inline_bind_and_compile(c, n, fn, argc, ce);
}

static int comp_call(Ctx *c, ASTNode *n) {
    const char *name = n->str_val ? n->str_val : "";
    int argc = n->child_count;

    if ((!strcmp(name, "len") || !strcmp(name, "str.len") ||
         !strcmp(name, "list.len") || !strcmp(name, "map.len")) && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        uint8_t ta = c->vregs[a].type;
        if (ta == VAL_MAP) {
            /* only len(m) and map.len(m); str.len(m)/list.len(m) error in VM */
            if (strcmp(name, "len") != 0 && strcmp(name, "map.len") != 0) {
                c->fail = 1; return -1;
            }
        } else if (ta != VAL_STR && ta != VAL_LIST) {
            c->fail = 1; return -1;
        }
        if (ta == VAL_STR && c->vregs[a].is_const) {
            return make_const(c, VAL_INT,
                              (uint64_t)bx_str_chars(const_str(c, a)),
                              n->line, n->col);
        }
        int t = new_temp(c, VAL_INT);
        emit(c, IR_LEN, a, 0, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "str.from") && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        VReg *va = &c->vregs[a];
        if (va->type != VAL_INT && va->type != VAL_FLOAT && va->type != VAL_BOOL) {
            c->fail = 1; return -1;
        }
        if (va->is_const) {
            char *plain;
            if (va->type == VAL_INT) plain = value_to_str(val_int((long long)va->cval));
            else if (va->type == VAL_FLOAT) {
                double d; uint64_t u = va->cval; memcpy(&d, &u, sizeof(d));
                plain = value_to_str(val_float(d));
            } else plain = value_to_str(val_bool(va->cval ? 1 : 0));
            int t = make_const_str(c, plain, n->line, n->col);
            bx_free(plain);
            return t;
        }
        int t = new_temp(c, VAL_STR);
        emit(c, IR_FROM, a, 0, t, 0, 0, n->line, n->col);
        return t;
    }
    if (argc == 1 && (!strcmp(name, "str.upper") || !strcmp(name, "str.lower") ||
                      !strcmp(name, "str.trim"))) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        if (c->vregs[a].type != VAL_STR) { c->fail = 1; return -1; }
        uint8_t op = !strcmp(name, "str.upper") ? IR_UPPER :
                     !strcmp(name, "str.lower") ? IR_LOWER : IR_TRIM;
        if (c->vregs[a].is_const) {
            const char *s = const_str(c, a);
            char *res;
            if (op == IR_UPPER) res = sjit_rt_upper(s);
            else if (op == IR_LOWER) res = sjit_rt_lower(s);
            else res = sjit_rt_trim(s);
            int t = make_const_str(c, res, n->line, n->col);
            bx_str_release(res);
            return t;
        }
        int t = new_temp(c, VAL_STR);
        emit(c, op, a, 0, t, 0, 0, n->line, n->col);
        return t;
    }
    if (argc == 2 && (!strcmp(name, "str.starts_with") ||
                      !strcmp(name, "str.ends_with") || !strcmp(name, "str.has") ||
                      !strcmp(name, "str.index"))) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_STR || c->vregs[b].type != VAL_STR) {
            c->fail = 1; return -1;
        }
        int is_idx = !strcmp(name, "str.index");
        int is_const = c->vregs[a].is_const && c->vregs[b].is_const;
        uint8_t op = !strcmp(name, "str.starts_with") ? IR_STARTS :
                     !strcmp(name, "str.ends_with") ? IR_ENDS :
                     !strcmp(name, "str.has") ? IR_HAS : IR_INDEX;
        if (is_const) {
            long long res;
            const char *sa = const_str(c, a), *sb = const_str(c, b);
            if (op == IR_STARTS) res = sjit_rt_starts_with(sa, sb);
            else if (op == IR_ENDS) res = sjit_rt_ends_with(sa, sb);
            else if (op == IR_HAS) res = sjit_rt_has(sa, sb);
            else res = sjit_rt_index(sa, sb);
            return make_const(c, is_idx ? VAL_INT : VAL_BOOL, (uint64_t)res,
                              n->line, n->col);
        }
        int t = new_temp(c, is_idx ? VAL_INT : VAL_BOOL);
        emit(c, op, a, b, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "str.repeat") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_STR || c->vregs[b].type != VAL_INT) {
            c->fail = 1; return -1;
        }
        if (c->vregs[a].is_const && c->vregs[b].is_const) {
            long long cnt = (long long)c->vregs[b].cval;
            const char *s = const_str(c, a);
            size_t sl0 = strlen(s), rep0 = cnt >= 0 ? (size_t)cnt : 0;
            int safe = cnt >= 0 &&
                       (rep0 == 0 || sl0 <= (SIZE_MAX - 1) / rep0) &&
                       (rep0 == 0 || sl0 * rep0 < (size_t)BX_STR_REPEAT_MAX_BYTES);
            if (safe) {
                /* constant, non-erroring repeat folds like the VM's own
                   literal folding of concatenations */
                size_t sl = strlen(s), rep = (size_t)cnt;
                char *buf = (char *)bx_malloc(sl * rep + 1);
                char *p = buf;
                for (size_t i = 0; i < rep; i++) { memcpy(p, s, sl); p += sl; }
                *p = '\0';
                int t = make_const_str(c, buf, n->line, n->col);
                bx_free(buf);
                return t;
            }
            /* erroring or huge repeat stays a runtime op for exact errors */
        }
        int t = new_temp(c, VAL_STR);
        emit(c, IR_REPEAT, a, b, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "str.split") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_STR || c->vregs[b].type != VAL_STR) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_LIST);
        if (t < 0) return -1;
        c->vregs[t].elem = VAL_STR;   /* str.split always yields str items */
        emit(c, IR_SPLIT, a, b, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "str.join") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_LIST || c->vregs[b].type != VAL_STR) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_STR);
        emit(c, IR_JOIN, a, b, t, 0, 0, n->line, n->col);
        return t;
    }
    /* P4: str.bytes(s) -> int byte length (BxStrHdr.len, like OP_STR_BYTES);
       a non-string argument declines so the VM raises its exact error. */
    if (!strcmp(name, "str.bytes") && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        if (c->vregs[a].type != VAL_STR) { c->fail = 1; return -1; }
        if (c->vregs[a].is_const) {
            long long bytes = (long long)bx_str_byte_len(const_str(c, a));
            return make_const(c, VAL_INT, (uint64_t)bytes, n->line, n->col);
        }
        int t = new_temp(c, VAL_INT);
        if (t < 0) return -1;
        if (emit(c, IR_STR_BYTES, a, 0, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    /* P4: str.char(s, i) -> one UTF-8 code point (negative index counts
       from the end).  Non-string s or non-int i declines so the VM raises
       its exact argument errors; the runtime helper raises the range error
       with the VM's "str.char() index out of range" text. */
    if (!strcmp(name, "str.char") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_STR || c->vregs[b].type != VAL_INT) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_STR);
        if (t < 0) return -1;
        if (emit(c, IR_STR_CHAR, a, b, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "str.replace") && argc == 3) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        int d = comp_expr(c, n->children[2]);
        if (d < 0) return -1;
        if (c->vregs[a].type != VAL_STR || c->vregs[b].type != VAL_STR ||
            c->vregs[d].type != VAL_STR) {
            /* non-string arg: let the VM raise its exact error */
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_STR);
        if (t < 0) return -1;
        emit(c, IR_REPLACE, a, b, t, 0, (uint64_t)d, n->line, n->col);
        return t;
    }
    /* ── Stage 3: list builtins ── */
    if ((!strcmp(name, "list.first") || !strcmp(name, "list.last")) && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        VReg *va = &c->vregs[a];
        if (va->type != VAL_LIST || va->elem == ELEM_UNSET) { c->fail = 1; return -1; }
        int t = new_temp(c, va->elem);
        if (t < 0) return -1;
        emit(c, !strcmp(name, "list.first") ? IR_LIST_FIRST : IR_LIST_LAST,
             a, 0, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "list.slice") && argc == 3) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        int d = comp_expr(c, n->children[2]);
        if (d < 0) return -1;
        if (c->vregs[a].type != VAL_LIST || c->vregs[b].type != VAL_INT ||
            c->vregs[d].type != VAL_INT) {
            /* non-list / non-int arg: let the VM raise its exact error */
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_LIST);
        if (t < 0) return -1;
        c->vregs[t].elem = c->vregs[a].elem;
        emit(c, IR_LIST_SLICE, a, b, t, 0, (uint64_t)d, n->line, n->col);
        return t;
    }
    /* P4-4: list.merge(a, b) -> new list, a's items then b's items (cloned).
       Both arguments must be typed lists with the same (or both unset,
       unlocked = known-empty) element type; anything else declines so the
       VM raises its own error or handles the mixed/untyped case. */
    if (!strcmp(name, "list.merge") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        VReg *va = &c->vregs[a], *vb = &c->vregs[b];
        if (va->type != VAL_LIST || vb->type != VAL_LIST) { c->fail = 1; return -1; }
        if (va->elem != vb->elem) { c->fail = 1; return -1; }
        if (va->elem == ELEM_UNSET && (va->elem_locked || vb->elem_locked)) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_LIST);
        if (t < 0) return -1;
        c->vregs[t].elem = va->elem;
        if (emit(c, IR_LIST_MERGE, a, b, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "list.push") && argc == 2) {
        if (n->children[0]->type != NODE_IDENTIFIER) { c->fail = 1; return -1; }
        int lv = resolve_var(c, n->children[0]->str_val ? n->children[0]->str_val : "");
        if (lv < 0 || c->vregs[lv].type != VAL_LIST) { c->fail = 1; return -1; }
        cap_mark_written(c, lv);
        int v = comp_expr(c, n->children[1]);
        if (v < 0) return -1;
        uint8_t vt = c->vregs[v].type;
        if (!is_scalar_elem(vt)) { c->fail = 1; return -1; }
        if (c->vregs[lv].elem == ELEM_UNSET) {
            if (c->vregs[lv].elem_locked) { c->fail = 1; return -1; }
            c->vregs[lv].elem = vt;
        } else if (c->vregs[lv].elem != vt) { c->fail = 1; return -1; }
        if (emit(c, IR_LIST_PUSH, lv, v, 0, 0, 0, n->line, n->col) < 0) return -1;
        return make_const(c, VAL_NONE, 0, n->line, n->col);
    }
    if (!strcmp(name, "list.pop") && argc == 1) {
        if (n->children[0]->type != NODE_IDENTIFIER) { c->fail = 1; return -1; }
        int lv = resolve_var(c, n->children[0]->str_val ? n->children[0]->str_val : "");
        if (lv < 0 || c->vregs[lv].type != VAL_LIST ||
            c->vregs[lv].elem == ELEM_UNSET) { c->fail = 1; return -1; }
        cap_mark_written(c, lv);
        int t = new_temp(c, c->vregs[lv].elem);
        if (t < 0) return -1;
        emit(c, IR_LIST_POP, lv, 0, t, 0, 0, n->line, n->col);
        return t;
    }
    if (!strcmp(name, "list.sort") && argc == 1) {
        if (n->children[0]->type != NODE_IDENTIFIER) { c->fail = 1; return -1; }
        int lv = resolve_var(c, n->children[0]->str_val ? n->children[0]->str_val : "");
        if (lv < 0 || c->vregs[lv].type != VAL_LIST ||
            c->vregs[lv].elem == ELEM_UNSET) { c->fail = 1; return -1; }
        cap_mark_written(c, lv);
        if (emit(c, IR_LIST_SORT, lv, 0, 0, 0, 0, n->line, n->col) < 0) return -1;
        return make_const(c, VAL_NONE, 0, n->line, n->col);
    }
    /* ── Stage 4: map builtins ── */
    if (!strcmp(name, "map.has") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[a].type != VAL_MAP || c->vregs[b].type != VAL_STR) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_BOOL);
        if (t < 0) return -1;
        if (emit(c, IR_MAP_HAS, a, b, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "map.keys") && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        if (c->vregs[a].type != VAL_MAP) { c->fail = 1; return -1; }
        int t = new_temp(c, VAL_LIST);
        if (t < 0) return -1;
        c->vregs[t].elem = VAL_STR;
        if (emit(c, IR_MAP_KEYS, a, 0, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "map.vals") && argc == 1) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        if (c->vregs[a].type != VAL_MAP || c->vregs[a].elem == ELEM_UNSET) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_LIST);
        if (t < 0) return -1;
        c->vregs[t].elem = c->vregs[a].elem;
        if (emit(c, IR_MAP_VALS, a, 0, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "map.get") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        VReg *vb = &c->vregs[a];
        if (vb->type != VAL_MAP || c->vregs[b].type != VAL_STR ||
            vb->elem == ELEM_UNSET) { c->fail = 1; return -1; }
        /* Definite-key analysis: only a literal key statically proven present
           is compiled natively; otherwise the VM runs the call (missing key
           returns none there). */
        if (n->children[1]->type != NODE_STRING_LIT) { c->fail = 1; return -1; }
        const char *k = n->children[1]->str_val ? n->children[1]->str_val : "";
        if (!vb->map_tracked || !map_vreg_has_key(vb, k)) { c->fail = 1; return -1; }
        int t = new_temp(c, vb->elem);
        if (t < 0) return -1;
        if (emit(c, IR_MAP_GET, a, b, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    if (!strcmp(name, "map.del") && argc == 2) {
        if (n->children[0]->type != NODE_IDENTIFIER) { c->fail = 1; return -1; }
        int lv = resolve_var(c, n->children[0]->str_val ? n->children[0]->str_val : "");
        if (lv < 0 || c->vregs[lv].type != VAL_MAP) { c->fail = 1; return -1; }
        cap_mark_written(c, lv);
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        if (c->vregs[b].type != VAL_STR) { c->fail = 1; return -1; }
        if (emit(c, IR_MAP_DEL, lv, b, 0, 0, 0, n->line, n->col) < 0) return -1;
        if (n->children[1]->type == NODE_STRING_LIT)
            map_key_remove(&c->vregs[lv], n->children[1]->str_val);
        else
            map_key_untrack(&c->vregs[lv]);
        return make_const(c, VAL_NONE, 0, n->line, n->col);
    }
    /* P4-4: map.merge(a, b) -> new map, a's entries then b's (b wins on a
       key conflict and moves the key to the end, as in OP_MAP_MERGE).  Both
       arguments must be maps with the same element type (both unset only
       when unlocked = known-empty); otherwise decline.  Key tracking needs
       both inputs tracked; the result's keys are the union (a's then b's). */
    if (!strcmp(name, "map.merge") && argc == 2) {
        int a = comp_expr(c, n->children[0]);
        if (a < 0) return -1;
        int b = comp_expr(c, n->children[1]);
        if (b < 0) return -1;
        VReg *va = &c->vregs[a], *vb = &c->vregs[b];
        if (va->type != VAL_MAP || vb->type != VAL_MAP) { c->fail = 1; return -1; }
        if (va->elem != vb->elem) { c->fail = 1; return -1; }
        if (va->elem == ELEM_UNSET && (va->elem_locked || vb->elem_locked)) {
            c->fail = 1; return -1;
        }
        int t = new_temp(c, VAL_MAP);
        if (t < 0) return -1;
        c->vregs[t].elem = va->elem;
        if (va->map_tracked && vb->map_tracked) {
            c->vregs[t].map_tracked = 1;
            c->vregs[t].map_nkeys = 0;
            for (int i = 0; i < va->map_nkeys; i++)
                map_key_add(&c->vregs[t], va->map_keys[i]);
            for (int i = 0; i < vb->map_nkeys; i++)
                map_key_add(&c->vregs[t], vb->map_keys[i]);
        }
        if (emit(c, IR_MAP_MERGE, a, b, t, 0, 0, n->line, n->col) < 0) return -1;
        return t;
    }
    /* ── Stage 5a/5b: call to a known function (inlined) ──
       A caller local named like the callee is a function value held in a
       local: that shape is declined (not a function-valued parameter). */
    if (!name[0] || strchr(name, '.') || is_vm_special_call_name(name) ||
        c->inline_depth > 0 || find_local(c, name) >= 0) {
        c->fail = 1;   /* other builtins, local function values, nested: VM */
        return -1;
    }
    int irv;
    int fpi = find_fn_param(c, name);
    if (fpi >= 0) {
        irv = comp_inline_param_call(c, n, fpi, argc);
    } else {
        int ai = find_alias(c, name);
        if (ai >= 0) irv = comp_inline_alias_call(c, n, ai, argc);
        else irv = comp_inline_call(c, n, name, argc);
    }
    if (irv < 0) { c->fail = 1; return -1; }
    return irv;
}

static int comp_expr(Ctx *c, ASTNode *n) {
    if (!n || c->fail) { c->fail = 1; return -1; }
    switch (n->type) {
        case NODE_STRING_LIT:
            return make_const_str(c, n->str_val ? n->str_val : "", n->line, n->col);
        case NODE_INT_LIT:
            return make_const(c, VAL_INT, (uint64_t)n->int_val, n->line, n->col);
        case NODE_FLOAT_LIT:
            return make_const(c, VAL_FLOAT, dbl_bits(n->float_val), n->line, n->col);
        case NODE_BOOL_LIT:
            return make_const(c, VAL_BOOL, (uint64_t)(n->bool_val ? 1 : 0),
                              n->line, n->col);
        case NODE_NONE_LIT:
            return make_const(c, VAL_NONE, 0, n->line, n->col);
        case NODE_IDENTIFIER: {
            int lv = resolve_var(c, n->str_val ? n->str_val : "");
            if (lv < 0) { c->fail = 1; return -1; }   /* unresolved: VM */
            int t = new_temp(c, c->vregs[lv].type);
            if (t < 0) return -1;
            c->vregs[t].elem = c->vregs[lv].elem;
            c->vregs[t].from_local = lv;
            if (c->vregs[lv].type == VAL_MAP)
                map_key_copy(&c->vregs[t], &c->vregs[lv]);
            emit(c, IR_LOAD, lv, 0, t, 0, 0, n->line, n->col);
            return t;
        }
        case NODE_MAP_LIT: {
            int cnt = n->child_count;
            if (cnt % 2 != 0) { c->fail = 1; return -1; }
            int pairs = cnt / 2;
            if (pairs > 255) { c->fail = 1; return -1; }   /* VM bytecode limit */
            int vtmp[256];
            uint8_t etype = ELEM_UNSET;
            for (int i = 0; i < pairs; i++) {
                ASTNode *kn = n->children[2 * i];
                if (!kn || kn->type != NODE_STRING_LIT) { c->fail = 1; return -1; }
                int v = comp_expr(c, n->children[2 * i + 1]);
                if (v < 0) return -1;
                uint8_t tv = c->vregs[v].type;
                if (!is_scalar_elem(tv)) { c->fail = 1; return -1; } /* nested/mixed */
                if (i == 0) etype = tv;
                else if (tv != etype) { c->fail = 1; return -1; }
                vtmp[i] = v;
            }
            int out = new_temp(c, VAL_MAP);
            if (out < 0) return -1;
            c->vregs[out].elem = etype;           /* ELEM_UNSET for `#{}` */
            c->vregs[out].map_tracked = 1;
            c->vregs[out].map_nkeys = 0;
            /* All-constant non-empty literal: build the map once at compile
               time and clone it (COW-shared, refcount bump) on each call.
               Anything mutated later still copies through value.c's map_cow,
               because the template holds its own reference. */
            int all_const = pairs > 0 && c->tmpl_count < SJIT_MAX_TMPL;
            for (int i = 0; i < pairs && all_const; i++)
                if (!c->vregs[vtmp[i]].is_const) all_const = 0;
            if (all_const) {
                BloomValue tv = val_map_empty();
                for (int i = 0; i < pairs; i++) {
                    ASTNode *kn = n->children[2 * i];
                    const char *k = kn->str_val ? kn->str_val : "";
                    BloomValue cv = const_vreg_value(&c->vregs[vtmp[i]]);
                    map_set(&tv, k, cv);
                }
                int idx = c->tmpl_count;
                c->tmpl[c->tmpl_count++] = tv;
                if (emit(c, IR_MAP_TMPL, 0, 0, out, 0, (uint64_t)idx,
                         n->line, n->col) < 0) return -1;
                for (int i = 0; i < pairs; i++) {
                    ASTNode *kn = n->children[2 * i];
                    map_key_add(&c->vregs[out], kn->str_val ? kn->str_val : "");
                }
                return out;
            }
            if (emit(c, IR_MAP_NEW, 0, 0, out, 0, 0, n->line, n->col) < 0) return -1;
            for (int i = 0; i < pairs; i++) {
                ASTNode *kn = n->children[2 * i];
                const char *k = kn->str_val ? kn->str_val : "";
                int kv = make_const_str(c, k, kn->line, kn->col);
                if (kv < 0) return -1;
                if (emit(c, IR_MAP_SET, out, kv, vtmp[i], 0, 0,
                         n->line, n->col) < 0) return -1;
                map_key_add(&c->vregs[out], k);
            }
            return out;
        }
        case NODE_LIST: {
            int cnt = n->child_count;
            if (cnt > 255) { c->fail = 1; return -1; }   /* VM bytecode limit */
            int etmp[256];
            uint8_t etype = ELEM_UNSET;
            for (int i = 0; i < cnt; i++) {
                int t = comp_expr(c, n->children[i]);
                if (t < 0) return -1;
                uint8_t tt = c->vregs[t].type;
                if (!is_scalar_elem(tt)) { c->fail = 1; return -1; }  /* nested/mixed */
                if (i == 0) etype = tt;
                else if (tt != etype) { c->fail = 1; return -1; }
                etmp[i] = t;
            }
            int out = new_temp(c, VAL_LIST);
            if (out < 0) return -1;
            c->vregs[out].elem = etype;     /* ELEM_UNSET for `[]` */
            emit(c, IR_LIST_NEW, 0, 0, out, 0, (uint64_t)cnt, n->line, n->col);
            for (int i = 0; i < cnt; i++)
                emit(c, IR_LIST_SET, out, etmp[i], 0, 0, (uint64_t)i,
                     n->line, n->col);
            return out;
        }
        case NODE_INDEX: {
            if (n->child_count != 2) { c->fail = 1; return -1; }
            int base = comp_expr(c, n->children[0]);
            if (base < 0) return -1;
            int idx = comp_expr(c, n->children[1]);
            if (idx < 0) return -1;
            VReg *vb = &c->vregs[base];
            if (vb->type == VAL_LIST) {
                if (vb->elem == ELEM_UNSET ||
                    c->vregs[idx].type != VAL_INT) { c->fail = 1; return -1; }
                int t = new_temp(c, vb->elem);
                if (t < 0) return -1;
                emit(c, IR_LIST_GET, base, idx, t, 0, 0, n->line, n->col);
                return t;
            }
            if (vb->type == VAL_MAP) {
                /* Native read only for a literal key statically proven present
                   (definite-key analysis); the result has the map's value
                   type, never `none`.  Everything else declines -> VM. */
                if (vb->elem == ELEM_UNSET ||
                    c->vregs[idx].type != VAL_STR) { c->fail = 1; return -1; }
                if (n->children[1]->type != NODE_STRING_LIT) { c->fail = 1; return -1; }
                const char *k = n->children[1]->str_val ? n->children[1]->str_val : "";
                if (!vb->map_tracked || !map_vreg_has_key(vb, k)) {
                    c->fail = 1; return -1;
                }
                int t = new_temp(c, vb->elem);
                if (t < 0) return -1;
                if (emit(c, IR_MAP_GET, base, idx, t, 0, 0, n->line, n->col) < 0)
                    return -1;
                return t;
            }
            c->fail = 1;
            return -1;
        }
        case NODE_BINARY_OP:
            return comp_binary(c, n);
        case NODE_UNARY_OP: {
            const char *op = n->str_val ? n->str_val : "";
            if (strcmp(op, "-") == 0 && n->child_count == 1) {
                /* Compile-time folding of -<numeric literal> only, same value
                   as the VM's own constant fold (so xs[-1] works). */
                ASTNode *A = n->children[0];
                if (A->type == NODE_INT_LIT)
                    return make_const(c, VAL_INT, (uint64_t)(-A->int_val),
                                      n->line, n->col);
                if (A->type == NODE_FLOAT_LIT)
                    return make_const(c, VAL_FLOAT, dbl_bits(-A->float_val),
                                      n->line, n->col);
                /* Polish 4: unary '-' on an int/float expression
                   (runtime overflow check for INT64_MIN). */
                int a = comp_expr(c, A);
                if (a < 0) return -1;
                uint8_t at = c->vregs[a].type;
                if (at != VAL_INT && at != VAL_FLOAT) { c->fail = 1; return -1; }
                int t = new_temp(c, at);
                if (t < 0) return -1;
                emit(c, at == VAL_INT ? IR_INEG : IR_FNEG, a, -1, t, 0, 0,
                     n->line, n->col);
                return t;
            }
            if (strcmp(op, "not") != 0 || n->child_count != 1) {
                c->fail = 1; return -1;
            }
            int a = comp_expr(c, n->children[0]);
            if (a < 0) return -1;
            if (c->vregs[a].type != VAL_BOOL) { c->fail = 1; return -1; }
            if (c->vregs[a].is_const) {
                return make_const(c, VAL_BOOL, (uint64_t)(c->vregs[a].cval == 0),
                                  n->line, n->col);
            }
            int t = new_temp(c, VAL_BOOL);
            emit(c, IR_NOT, a, 0, t, 0, 0, n->line, n->col);
            return t;
        }
        case NODE_CALL:
            return comp_call(c, n);
        default:
            c->fail = 1;
            return -1;
    }
}

/* ── Branch join for definite-key tracking ──────────────────────────────────
   Heap-allocated so nested ifs cannot blow the C stack. */
typedef struct MapKeySnap {
    int n;   /* number of locals that existed when the snapshot was taken */
    uint8_t tracked[SJIT_MAX_LOCALS];
    uint8_t nkeys[SJIT_MAX_LOCALS];
    const char *keys[SJIT_MAX_LOCALS][SJIT_MAX_KEYS];
} MapKeySnap;

static void map_snap_save(const Ctx *c, MapKeySnap *s) {
    memset(s, 0, sizeof(*s));
    s->n = c->nlocals;
    for (int li = 0; li < c->nlocals; li++) {
        const VReg *v = &c->vregs[c->locals[li]];
        s->tracked[li] = v->map_tracked;
        s->nkeys[li] = v->map_nkeys;
        if (v->map_nkeys > 0)
            memcpy(s->keys[li], v->map_keys,
                   (size_t)v->map_nkeys * sizeof(const char *));
    }
}

static void map_snap_restore(Ctx *c, const MapKeySnap *s) {
    int lim = s->n < c->nlocals ? s->n : c->nlocals;
    for (int li = 0; li < lim; li++) {
        VReg *v = &c->vregs[c->locals[li]];
        v->map_tracked = s->tracked[li];
        v->map_nkeys = s->nkeys[li];
        if (s->nkeys[li] > 0)
            memcpy(v->map_keys, s->keys[li],
                   (size_t)s->nkeys[li] * sizeof(const char *));
    }
}

/* acc := keys definitely present in both acc and br (or untracked). */
static void map_snap_intersect(MapKeySnap *acc, const MapKeySnap *br,
                               int nlocals) {
    int n = acc->n < br->n ? acc->n : br->n;
    if (n > nlocals) n = nlocals;
    for (int li = 0; li < n; li++) {
        if (!acc->tracked[li] || !br->tracked[li]) {
            acc->tracked[li] = 0;
            acc->nkeys[li] = 0;
            continue;
        }
        int out = 0;
        for (int j = 0; j < acc->nkeys[li]; j++) {
            const char *k = acc->keys[li][j];
            int found = 0;
            for (int m = 0; m < br->nkeys[li]; m++) {
                if (strcmp(br->keys[li][m], k) == 0) { found = 1; break; }
            }
            if (found) acc->keys[li][out++] = k;
        }
        acc->nkeys[li] = (uint8_t)out;
    }
    acc->n = n;
}

static int comp_stmt(Ctx *c, ASTNode *n, int in_if, int *terminated) {
    if (!n || c->fail) { c->fail = 1; return 0; }
    switch (n->type) {
        case NODE_LETX: {
            /* Polish 4: `letx` is allowed in if branches; the enclosing
               NODE_IF compiles each branch in a fresh lexical scope, so the
               local is visible only inside that branch (VM block scoping). */
            const char *name = n->str_val ? n->str_val : "";
            if (find_local(c, name) >= 0) { c->fail = 1; return 0; }
            if (n->child_count != 1) { c->fail = 1; return 0; }
            if (find_fn_param(c, name) >= 0 || find_alias(c, name) >= 0) {
                c->fail = 1; return 0;
            }
            /* Stage 5b: `letx f: g` where g is a function binding in the
               lookup env becomes a local function alias (no value local; a
               later `f(args)` call inlines g's body).  Only when g is a
               plain non-builtin identifier that is not a caller local /
               function parameter / alias, the binding is a function with a
               body and chunk, and nothing in the caller assigns to or
               redeclares g (so the captured value cannot change mid-call).
               The g binding is an entry requirement like a direct call. */
            ASTNode *rhs = n->children[0];
            if (c->inline_depth == 0 && c->loop_depth == 0 &&
                c->block_mode == 0 && !in_if &&
                rhs && rhs->type == NODE_IDENTIFIER &&
                rhs->str_val && rhs->str_val[0] &&
                !strchr(rhs->str_val, '.') &&
                !is_vm_special_call_name(rhs->str_val) &&
                find_local(c, rhs->str_val) < 0 &&
                find_fn_param(c, rhs->str_val) < 0 &&
                find_alias(c, rhs->str_val) < 0 &&
                c->lookup_env) {
                BloomValue *slot = env_get_ptr(c->lookup_env, rhs->str_val);
                if (slot && slot->type == VAL_FUNC && slot->func.body &&
                    slot->func.chunk && slot->func.pcount >= 0 &&
                    slot->func.pcount <= SJIT_MAX_PARAMS &&
                    !ast_touches_name(c->root_fn, rhs->str_val)) {
                    const void *fenv = (const void *)slot->func.closure_env;
                    int ri = req_record(c, rhs->str_val,
                                    (const void *)slot->func.body,
                                    (const void *)slot->func.chunk,
                                    slot->func.pcount, fenv);
                    if (c->alias_count >= SJIT_MAX_ALIASES || ri < 0) {
                        c->fail = 1; return 0;
                    }
                    int ai = c->alias_count++;
                    c->aliases[ai].name = str_intern(name);
                    c->aliases[ai].env_name = str_intern(rhs->str_val);
                    c->aliases[ai].body = (const void *)slot->func.body;
                    c->aliases[ai].chunk = (const void *)slot->func.chunk;
                    c->aliases[ai].pcount = slot->func.pcount;
                    c->aliases[ai].req_idx = ri;
                    c->aliases[ai].fenv = fenv;
                    return 1;
                }
            }
            int t = comp_expr(c, n->children[0]);
            if (t < 0) return 0;
            int lv = add_vreg(c, c->vregs[t].type, 1, name);
            if (lv < 0) return 0;
            c->vregs[lv].elem = c->vregs[t].elem;
            if (c->vregs[t].type == VAL_LIST && c->vregs[t].elem == ELEM_UNSET &&
                c->vregs[t].from_local >= 0) {
                /* Copy of a still-untyped list owned by another local: both
                   sides may share the same array, so neither may fix the
                   element type in place.  A fresh `/[]` literal is unique and
                   never locks. */
                c->vregs[lv].elem_locked = 1;
                c->vregs[c->vregs[t].from_local].elem_locked = 1;
            }
            if (c->vregs[t].type == VAL_MAP) {
                /* Same lock rule and initial key set for map aliases. */
                map_key_copy(&c->vregs[lv], &c->vregs[t]);
                if (c->vregs[t].elem == ELEM_UNSET &&
                    c->vregs[t].from_local >= 0) {
                    c->vregs[lv].elem_locked = 1;
                    c->vregs[c->vregs[t].from_local].elem_locked = 1;
                }
            }
            if (c->nlocals >= SJIT_MAX_LOCALS) { c->fail = 1; return 0; }
            c->locals[c->nlocals++] = lv;
            emit(c, IR_SETLOCAL, t, 0, lv, 0, 0, n->line, n->col);
            return 1;
        }
        case NODE_ASSIGN: {
            const char *name = n->str_val ? n->str_val : "";
            int lv = resolve_var(c, name);
            if (lv < 0) { c->fail = 1; return 0; }
            cap_mark_written(c, lv);
            if (n->child_count != 1) { c->fail = 1; return 0; }
            /* Stage 6d: a string binding that concatenates its own previous
               value inside a loop (`s = s + R`, or the same variable as any
               leaf of the `+` spine) is declined so the VM runs the loop
               with its in-place OP_APPEND fast path.  Native concat allocates
               a fresh string every iteration, which is O(n^2) for a growing
               string -- much slower than the VM fallback.  Only bare
               identifiers on the `+` spine count: expressions such as
               `str.upper(s) + "x"` also allocate in the VM, and stay native.
               Declining is always safe (VM produces the same result). */
            if (c->loop_depth > 0 && c->vregs[lv].type == VAL_STR &&
                cat_mentions_var(c, n->children[0], lv)) {
                c->fail = 1;
                return 0;
            }
            int t = comp_expr(c, n->children[0]);
            if (t < 0) return 0;
            if (c->vregs[t].type != c->vregs[lv].type) { c->fail = 1; return 0; }
            if (c->vregs[lv].type == VAL_LIST) {
                uint8_t re = c->vregs[t].elem, de = c->vregs[lv].elem;
                if (de == ELEM_UNSET) c->vregs[lv].elem = re;   /* upgrade */
                else if (re != de) { c->fail = 1; return 0; }   /* mismatch -> VM */
                if (re == ELEM_UNSET && c->vregs[t].from_local >= 0) {
                    if (c->vregs[lv].elem_locked) { c->fail = 1; return 0; }
                    c->vregs[lv].elem_locked = 1;
                    c->vregs[c->vregs[t].from_local].elem_locked = 1;
                } else {
                    /* Typed list, or a fresh `/[]` literal (unique, unlocked). */
                    c->vregs[lv].elem_locked = 0;
                }
            } else if (c->vregs[lv].type == VAL_MAP) {
                uint8_t re = c->vregs[t].elem, de = c->vregs[lv].elem;
                if (de == ELEM_UNSET) c->vregs[lv].elem = re;
                else if (re != de) { c->fail = 1; return 0; }
                if (re == ELEM_UNSET && c->vregs[t].from_local >= 0) {
                    if (c->vregs[lv].elem_locked) { c->fail = 1; return 0; }
                    c->vregs[lv].elem_locked = 1;
                    c->vregs[c->vregs[t].from_local].elem_locked = 1;
                } else {
                    c->vregs[lv].elem_locked = 0;
                }
                map_key_copy(&c->vregs[lv], &c->vregs[t]);
            }
            emit(c, IR_SETLOCAL, t, 0, lv, 0, 0, n->line, n->col);
            return 1;
        }
        case NODE_INDEX_ASSIGN: {
            if (n->child_count != 3 || n->children[0]->type != NODE_IDENTIFIER) {
                c->fail = 1; return 0;      /* nested/computed target: VM */
            }
            const char *name = n->children[0]->str_val ? n->children[0]->str_val : "";
            int lv = resolve_var(c, name);
            if (lv < 0) { c->fail = 1; return 0; }
            cap_mark_written(c, lv);
            uint8_t bt = c->vregs[lv].type;
            if (bt != VAL_LIST && bt != VAL_MAP) { c->fail = 1; return 0; }
            /* VM order: value evaluated first, then the index. */
            int v = comp_expr(c, n->children[2]);
            if (v < 0) return 0;
            int ix = comp_expr(c, n->children[1]);
            if (ix < 0) return 0;
            uint8_t vt = c->vregs[v].type;
            if (!is_scalar_elem(vt)) { c->fail = 1; return 0; }
            if (bt == VAL_LIST) {
                if (c->vregs[ix].type != VAL_INT) { c->fail = 1; return 0; }
                if (c->vregs[lv].elem == ELEM_UNSET) {
                    if (c->vregs[lv].elem_locked) { c->fail = 1; return 0; }
                    c->vregs[lv].elem = vt;
                } else if (c->vregs[lv].elem != vt) { c->fail = 1; return 0; }
                if (emit(c, IR_LIST_WRITE, lv, ix, v, 0, 0, n->line, n->col) < 0)
                    return 0;
                return 1;
            }
            /* Map keyed write: string key, scalar value of the map's type. */
            if (c->vregs[ix].type != VAL_STR) { c->fail = 1; return 0; }
            if (c->vregs[lv].elem == ELEM_UNSET) {
                if (c->vregs[lv].elem_locked) { c->fail = 1; return 0; }
                c->vregs[lv].elem = vt;
            } else if (c->vregs[lv].elem != vt) { c->fail = 1; return 0; }
            if (emit(c, IR_MAP_SET, lv, ix, v, 0, 0, n->line, n->col) < 0)
                return 0;
            if (n->children[1]->type == NODE_STRING_LIT) {
                map_key_add(&c->vregs[lv],
                            n->children[1]->str_val ? n->children[1]->str_val : "");
            } else {
                map_key_untrack(&c->vregs[lv]);
            }
            return 1;
        }
        case NODE_CALL: {
            int t = comp_expr(c, n);
            if (t < 0) return 0;
            emit(c, IR_RELEASE, t, 0, 0, 0, 0, n->line, n->col);
            return 1;
        }
        case NODE_INDEX: {
            int t = comp_expr(c, n);
            if (t < 0) return 0;
            emit(c, IR_RELEASE, t, 0, 0, 0, 0, n->line, n->col);
            return 1;
        }
        case NODE_RETURN: {
            if (c->block_mode) { c->fail = 1; return 0; }
            if (n->child_count != 1) { c->fail = 1; return 0; }
            int t = comp_expr(c, n->children[0]);
            if (t < 0) return 0;
            emit(c, IR_RET, t, 0, 0, 0, 0, n->line, n->col);
            *terminated = 1;
            return 1;
        }
        /* Stage 6b: loop jumps.  A branch that jumps away has no
           fallthrough, which is what *terminated means for code after it
           (dead code in that block declines to the VM, like after return). */
        case NODE_BREAK:
        case NODE_CONTINUE: {
            if (n->child_count != 0 || c->loop_depth == 0) {
                c->fail = 1; return 0;
            }
            int label = (n->type == NODE_BREAK) ? c->loop_break_label
                                                : c->loop_continue_label;
            if (label < 0 || emit(c, IR_JMP, 0, 0, 0, label, 0,
                                  n->line, n->col) < 0) {
                c->fail = 1; return 0;
            }
            *terminated = 1;
            return 1;
        }
        case NODE_IF: {
            int cnt = n->child_count;
            if (cnt < 2) { c->fail = 1; return 0; }
            int has_else = (cnt % 2) == 1;
            int pairs = has_else ? (cnt - 1) / 2 : cnt / 2;
            int end_label = c->next_label++;
            int all_ret = 1;
            int ok = 1;
            int have_acc = 0;
            MapKeySnap *pre = (MapKeySnap *)malloc(sizeof *pre);
            MapKeySnap *acc = (MapKeySnap *)malloc(sizeof *acc);
            MapKeySnap *br  = (MapKeySnap *)malloc(sizeof *br);
            if (!pre || !acc || !br) {
                free(pre); free(acc); free(br);
                c->fail = 1; return 0;
            }
            map_snap_save(c, pre);
            for (int p = 0; p < pairs && ok; p++) {
                /* Each condition runs in the pre-if key state: earlier
                   branches did not execute when this condition is tested. */
                map_snap_restore(c, pre);
                int cv = comp_expr(c, n->children[2 * p]);
                if (cv < 0) { ok = 0; break; }
                if (c->vregs[cv].type != VAL_BOOL) { c->fail = 1; ok = 0; break; }
                int next = c->next_label++;
                if (emit(c, IR_JZ, cv, 0, 0, next, 0, n->children[2 * p]->line,
                         n->children[2 * p]->col) < 0) { ok = 0; break; }
                map_snap_restore(c, pre);
                int term = 0;
                int br_scope = enter_scope(c, 0);
                if (!comp_block(c, n->children[2 * p + 1], 1, &term)) {
                    leave_scope(c, br_scope);
                    ok = 0; break;
                }
                leave_scope(c, br_scope);
                if (!term) all_ret = 0;
                map_snap_save(c, br);
                if (!have_acc) { *acc = *br; have_acc = 1; }
                else map_snap_intersect(acc, br, c->nlocals);
                if (emit(c, IR_JMP, 0, 0, 0, end_label, 0, n->line, n->col) < 0 ||
                    emit(c, IR_LABEL, 0, 0, 0, next, 0, n->line, n->col) < 0) {
                    ok = 0; break;
                }
            }
            if (ok && has_else) {
                map_snap_restore(c, pre);
                int term = 0;
                int br_scope = enter_scope(c, 0);
                if (!comp_block(c, n->children[cnt - 1], 1, &term)) {
                    leave_scope(c, br_scope);
                    ok = 0;
                } else {
                    leave_scope(c, br_scope);
                    if (!term) all_ret = 0;
                    map_snap_save(c, br);
                    if (!have_acc) { *acc = *br; have_acc = 1; }
                    else map_snap_intersect(acc, br, c->nlocals);
                }
            } else if (ok) {
                /* Implicit no-else branch: the pre-if state also flows out
                   of the if, so intersect with it. */
                all_ret = 0;
                if (!have_acc) { *acc = *pre; have_acc = 1; }
                else map_snap_intersect(acc, pre, c->nlocals);
            }
            if (ok) {
                map_snap_restore(c, acc);
                if (emit(c, IR_LABEL, 0, 0, 0, end_label, 0, n->line, n->col) < 0)
                    ok = 0;
            }
            free(pre); free(acc); free(br);
            if (!ok) return 0;
            if (all_ret) *terminated = 1;
            return 1;
        }
        default:
            c->fail = 1;   /* loops, probe, try, index, lists literals: VM */
            return 0;
    }
}

static int comp_block(Ctx *c, ASTNode *blk, int in_if, int *terminated) {
    if (!blk || blk->type != NODE_BLOCK) { c->fail = 1; return 0; }
    for (int i = 0; i < blk->child_count; i++) {
        if (*terminated) { c->fail = 1; return 0; }   /* dead code after return */
        if (!comp_stmt(c, blk->children[i], in_if, terminated)) return 0;
    }
    return 1;
}

/* ── Stage 6b: whole-loop compile ─────────────────────────────────────────── */

/* Polish 4: a loop-carried tracked map may grow during the body (for
   example `letx m: #{}` followed by `m["a"] = i`), but every key that was
   present at the guarded entry must still be definitely present after one
   iteration.  The entry guard only requires the pre-body keys (a subset);
   extra keys are harmless because reads of a key this iteration added are
   only compiled after its write.  A deletion of an entry key (or losing key
   tracking entirely) would make the next iteration's condition unsound, so
   it declines to the VM. */
static int loop_maps_stable(Ctx *c) {
    for (int i = 0; i < c->cap_count; i++) {
        int lv = c->caps[i].local;
        VReg *v = &c->vregs[lv];
        if (v->type != VAL_MAP) continue;
        if (!c->caps[i].pre_tracked) continue;
        if (!v->map_tracked) return 0;
        for (int k = 0; k < c->caps[i].pre_nkeys; k++) {
            const char *key = c->caps[i].pre_keys[k];
            if (!key || !map_vreg_has_key(v, key)) return 0;
        }
    }
    return 1;
}

/* Declare a native-only local of the current compile scope. */
static int loop_new_local(Ctx *c, uint8_t type, const char *name) {
    if (c->nlocals >= SJIT_MAX_LOCALS) { c->fail = 1; return -1; }
    int lv = add_vreg(c, type, 1, name);
    if (lv < 0) return -1;
    c->locals[c->nlocals++] = lv;
    return lv;
}

/* Compile the whole `cycle while` loop as one native body:
       top:   cond -> JZ end
              body (fresh local-name scope)
              JMP top
       end:   RET_NONE
   break jumps to end, continue jumps to top.  Any unsupported construct
   sets c->fail so the caller declines the loop to the VM. */
static int comp_loop_while(Ctx *c, ASTNode *n) {
    if (!n || n->type != NODE_LOOP_WHILE || n->child_count != 2 ||
        c->loop_depth != 0) {
        c->fail = 1; return 0;
    }
    ASTNode *cond = n->children[0];
    ASTNode *body = n->children[1];
    if (!cond || !body || body->type != NODE_BLOCK) {
        c->fail = 1; return 0;
    }
    int top = c->next_label++;
    int end = c->next_label++;
    int saved_break = c->loop_break_label;
    int saved_cont = c->loop_continue_label;
    c->loop_break_label = end;
    c->loop_continue_label = top;
    c->loop_depth++;
    int ok = 1;

    if (emit(c, IR_LABEL, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    int cv = ok ? comp_expr(c, cond) : -1;
    if (cv < 0) ok = 0;
    else if (c->vregs[cv].type != VAL_BOOL) { c->fail = 1; ok = 0; }
    if (ok && emit(c, IR_JZ, cv, 0, 0, end, 0, cond->line, cond->col) < 0)
        ok = 0;

    if (ok) {
        int saved_scope = enter_scope(c, 0);   /* body locals: fresh scope per iteration */
        int term = 0;
        if (!comp_block(c, body, 0, &term)) ok = 0;
        leave_scope(c, saved_scope);
    }
    /* Prove loop-top container assumptions: every captured tracked map's
       key set must be the same after one iteration as at the entry we will
       guard.  (List/map element types are checked on every write and are
       part of the entry guard, so only map key sets need this check.) */
    if (ok && !loop_maps_stable(c)) ok = 0;
    if (ok && emit(c, IR_JMP, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, end, 0, n->line, n->col) < 0) ok = 0;

    c->loop_depth--;
    c->loop_break_label = saved_break;
    c->loop_continue_label = saved_cont;
    if (!ok) { c->fail = 1; return 0; }
    return 1;
}

/* Polish 3: compile `cycle N` as one native body:
       cnt = <count expr>            (int only; other types decline to VM)
       top:   JEQ cnt <= 0 -> end
              body (fresh local-name scope per iteration)
       cont:  cnt = cnt - 1
              JMP top
       end:   RET_NONE
   break jumps to end, continue jumps to cont (the decrement), matching
   NODE_LOOP_TIMES in vm.c.  Loop-condition temps/constants are emitted
   inside the loop so the backward edge re-materialises them. */
static int comp_loop_times(Ctx *c, ASTNode *n) {
    if (!n || n->type != NODE_LOOP_TIMES || n->child_count != 2 ||
        c->loop_depth != 0) {
        c->fail = 1; return 0;
    }
    ASTNode *cnt = n->children[0];
    ASTNode *body = n->children[1];
    if (!cnt || !body || body->type != NODE_BLOCK) { c->fail = 1; return 0; }

    int top = c->next_label++;
    int cont = c->next_label++;
    int end = c->next_label++;
    int saved_break = c->loop_break_label;
    int saved_cont = c->loop_continue_label;
    c->loop_break_label = end;
    c->loop_continue_label = cont;
    c->loop_depth++;
    int ok = 1;

    int cv = comp_expr(c, cnt);
    if (cv < 0) ok = 0;
    else if (c->vregs[cv].type != VAL_INT) { c->fail = 1; ok = 0; }
    int cnt_lv = -1;
    if (ok) {
        cnt_lv = loop_new_local(c, VAL_INT, "\x01" "cnt");
        if (cnt_lv < 0) ok = 0;
    }
    if (ok && emit(c, IR_SETLOCAL, cv, 0, cnt_lv, 0, 0, n->line, n->col) < 0)
        ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    if (ok) {
        int zero = make_const(c, VAL_INT, 0, n->line, n->col);
        int ctr = new_temp(c, VAL_INT);
        int cmp = new_temp(c, VAL_BOOL);
        if (zero < 0 || ctr < 0 || cmp < 0 ||
            emit(c, IR_LOAD, cnt_lv, 0, ctr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_GT, ctr, zero, cmp, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_JZ, cmp, 0, 0, end, 0, n->line, n->col) < 0)
            ok = 0;
    }
    if (ok) {
        int saved_scope = enter_scope(c, 0);
        int term = 0;
        if (!comp_block(c, body, 0, &term)) ok = 0;
        leave_scope(c, saved_scope);
    }
    if (ok && !loop_maps_stable(c)) ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, cont, 0, n->line, n->col) < 0) ok = 0;
    if (ok) {
        int ctr = new_temp(c, VAL_INT);
        int one = make_const(c, VAL_INT, 1, n->line, n->col);
        int nv = new_temp(c, VAL_INT);
        if (ctr < 0 || one < 0 || nv < 0 ||
            emit(c, IR_LOAD, cnt_lv, 0, ctr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_ISUB, ctr, one, nv, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_SETLOCAL, nv, 0, cnt_lv, 0, 0, n->line, n->col) < 0)
            ok = 0;
    }
    if (ok && emit(c, IR_JMP, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, end, 0, n->line, n->col) < 0) ok = 0;

    c->loop_depth--;
    c->loop_break_label = saved_break;
    c->loop_continue_label = saved_cont;
    if (!ok) { c->fail = 1; return 0; }
    return 1;
}

/* Polish 3: compile `cycle each` over a typed list (known scalar element
   type) or a string as one native body:
       iter = <iterator expr>        (snapshot; list COW-shared, str retained)
       idx  = 0
       top:   idx < len(iter) -> body else end
              body scope: loop vars <- (idx,) element
              body
       cont:  idx = idx + 1
              JMP top
       end:   RET_NONE
   Single variable gets the element; two variables (`each a, b in xs`) give
   the index in a and the element in b (VM list/string order).  Maps,
   @throttle, unknown/mixed element types and non-list/string iterators
   decline to the VM. */
static int comp_loop_each(Ctx *c, ASTNode *n) {
    if (!n || n->type != NODE_LOOP_EACH || n->child_count != 2 ||
        c->loop_depth != 0) {
        c->fail = 1; return 0;
    }
    if (n->throttle) { c->fail = 1; return 0; }
    ASTNode *itn = n->children[0];
    ASTNode *body = n->children[1];
    if (!itn || !body || body->type != NODE_BLOCK ||
        !n->str_val || !n->str_val[0]) {
        c->fail = 1; return 0;
    }
    if (n->index_var &&
        (!n->index_var[0] || strcmp(n->str_val, n->index_var) == 0)) {
        c->fail = 1; return 0;
    }

    int top = c->next_label++;
    int cont = c->next_label++;
    int end = c->next_label++;
    int saved_break = c->loop_break_label;
    int saved_cont = c->loop_continue_label;
    c->loop_break_label = end;
    c->loop_continue_label = cont;
    c->loop_depth++;
    int ok = 1;

    /* Evaluate the iterator once (loop_depth > 0 so a captured list infers
       its element type and gets a container guard at entry). */
    int iv = comp_expr(c, itn);
    uint8_t it = 0, elem = ELEM_UNSET;
    if (iv < 0) ok = 0;
    else {
        it = c->vregs[iv].type;
        if (it == VAL_LIST) {
            elem = c->vregs[iv].elem;
            if (elem == ELEM_UNSET || !is_scalar_elem(elem)) {
                c->fail = 1; ok = 0;
            }
        } else if (it == VAL_STR) {
            elem = VAL_STR;
        } else {
            c->fail = 1; ok = 0;
        }
    }
    int iter_lv = -1;
    if (ok) {
        iter_lv = loop_new_local(c, it, "\x01" "iter");
        if (iter_lv < 0) ok = 0;
        else c->vregs[iter_lv].elem = (it == VAL_LIST) ? elem : ELEM_UNSET;
    }
    if (ok && emit(c, IR_SETLOCAL, iv, 0, iter_lv, 0, 0, n->line, n->col) < 0)
        ok = 0;

    int idx_lv = -1;
    if (ok) {
        idx_lv = loop_new_local(c, VAL_INT, "\x01" "i");
        if (idx_lv < 0) ok = 0;
    }
    if (ok) {
        int z = make_const(c, VAL_INT, 0, n->line, n->col);
        if (z < 0 || emit(c, IR_SETLOCAL, z, 0, idx_lv, 0, 0,
                          n->line, n->col) < 0)
            ok = 0;
    }
    if (ok && emit(c, IR_LABEL, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    if (ok) {
        int idxr = new_temp(c, VAL_INT);
        int lenr = new_temp(c, VAL_INT);
        int cmpr = new_temp(c, VAL_BOOL);
        if (idxr < 0 || lenr < 0 || cmpr < 0 ||
            emit(c, IR_LOAD, idx_lv, 0, idxr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_LEN, iter_lv, 0, lenr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_LT, idxr, lenr, cmpr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_JZ, cmpr, 0, 0, end, 0, n->line, n->col) < 0)
            ok = 0;
    }

    int saved_scope = c->scope_cur;
    if (ok) {
        (void)enter_scope(c, 0);          /* fresh body scope per iteration */
        int lv1 = loop_new_local(c, n->index_var ? VAL_INT : elem,
                                 n->str_val);
        int lv2 = -1;
        if (lv1 < 0) ok = 0;
        if (ok && n->index_var) {
            lv2 = loop_new_local(c, elem, n->index_var);
            if (lv2 < 0) ok = 0;
        }
        if (ok) {
            int idxr = new_temp(c, VAL_INT);
            int ev = new_temp(c, elem);
            if (idxr < 0 || ev < 0 ||
                emit(c, IR_LOAD, idx_lv, 0, idxr, 0, 0,
                     n->line, n->col) < 0 ||
                emit(c, it == VAL_LIST ? IR_LIST_GET : IR_STR_GET,
                     iter_lv, idxr, ev, 0, 0, n->line, n->col) < 0)
                ok = 0;
            if (ok && n->index_var &&
                emit(c, IR_SETLOCAL, idxr, 0, lv1, 0, 0,
                     n->line, n->col) < 0)
                ok = 0;
            if (ok && emit(c, IR_SETLOCAL, ev, 0,
                           n->index_var ? lv2 : lv1, 0, 0,
                           n->line, n->col) < 0)
                ok = 0;
        }
        if (ok) {
            int term = 0;
            if (!comp_block(c, body, 0, &term)) ok = 0;
        }
    }
    c->scope_cur = saved_scope;
    if (ok && !loop_maps_stable(c)) ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, cont, 0, n->line, n->col) < 0) ok = 0;
    if (ok) {
        int idxr = new_temp(c, VAL_INT);
        int one = make_const(c, VAL_INT, 1, n->line, n->col);
        int nv = new_temp(c, VAL_INT);
        if (idxr < 0 || one < 0 || nv < 0 ||
            emit(c, IR_LOAD, idx_lv, 0, idxr, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_IADD, idxr, one, nv, 0, 0, n->line, n->col) < 0 ||
            emit(c, IR_SETLOCAL, nv, 0, idx_lv, 0, 0, n->line, n->col) < 0)
            ok = 0;
    }
    if (ok && emit(c, IR_JMP, 0, 0, 0, top, 0, n->line, n->col) < 0) ok = 0;
    if (ok && emit(c, IR_LABEL, 0, 0, 0, end, 0, n->line, n->col) < 0) ok = 0;

    c->loop_depth--;
    c->loop_break_label = saved_break;
    c->loop_continue_label = saved_cont;
    if (!ok) { c->fail = 1; return 0; }
    return 1;
}

/* ── Register allocation ──────────────────────────────────────────────────── */

static int gprs[5] = { JIT_RBX, JIT_R12, JIT_R13, JIT_R14, JIT_R15 };

static void compute_intervals(Ctx *c) {
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (vr->is_local) { vr->def = -1; vr->last_use = c->icount; }
    }
    for (int i = 0; i < c->icount; i++) {
        IrIns *in = &c->ins[i];
        switch (in->op) {
            case IR_PARAM: case IR_CONST: case IR_LOAD: case IR_LEN: case IR_NOT:
            case IR_FROM: case IR_UPPER: case IR_LOWER: case IR_TRIM:
            case IR_CATN: {
                for (int k = 0; k < in->b; k++) {
                    int src = c->cat_pool[in->a + k];
                    if (src >= 0 && i > c->vregs[src].last_use)
                        c->vregs[src].last_use = i;
                }
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            }
            case IR_CAT: case IR_IADD: case IR_ISUB:
            case IR_IMUL: case IR_IDIV: case IR_IMOD:
            case IR_ITOF: case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
            case IR_INEG: case IR_FNEG:
            case IR_EQ: case IR_NE: case IR_LT: case IR_GT:
            case IR_LE: case IR_GE: case IR_STARTS: case IR_ENDS: case IR_HAS:
            case IR_INDEX: case IR_REPEAT: case IR_SPLIT: case IR_JOIN: {
                for (int k = 0; k < 2; k++) {
                    int src = k == 0 ? in->a : in->b;
                    if (src >= 0 && c->vregs[src].type != 0) {
                        if (in->a == src || in->b == src) {
                            if (i > c->vregs[src].last_use)
                                c->vregs[src].last_use = i;
                        }
                    }
                }
                /* operands are inputs only when the op actually reads them:
                   IR_LOAD reads a (local); others read a and (b if >= 0). */
                if (i > c->vregs[in->a >= 0 ? in->a : 0].last_use &&
                    in->a >= 0)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if (in->c >= 0) {
                    VReg *d = &c->vregs[in->c];
                    if (i < d->def) d->def = i;
                }
                break;
            }
            case IR_SETLOCAL: /* reads a, writes local c (already defined) */
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                break;
            case IR_RELEASE: case IR_RET:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                break;
            case IR_MOV:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_JZ:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                break;
            case IR_LIST_NEW: case IR_LIST_POP:
                if (in->c >= 0 && i < c->vregs[in->c].def) c->vregs[in->c].def = i;
                break;
            case IR_STR_BYTES:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_LIST_SET: case IR_LIST_GET: case IR_STR_GET: case IR_STR_CHAR:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if ((in->op == IR_LIST_GET || in->op == IR_STR_GET ||
                     in->op == IR_STR_CHAR) &&
                    in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_LIST_WRITE: case IR_LIST_PUSH:
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if (in->op == IR_LIST_WRITE && in->c >= 0 &&
                    i > c->vregs[in->c].last_use)
                    c->vregs[in->c].last_use = i;
                break;
            case IR_LIST_MERGE: case IR_MAP_MERGE:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_LIST_FIRST: case IR_LIST_LAST:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_LIST_SORT:
                break;
            case IR_REPLACE: case IR_LIST_SLICE: {
                int ins[3] = { in->a, in->b, (int)in->imm };
                for (int k = 0; k < 3; k++) {
                    int src = ins[k];
                    if (src >= 0 && src < c->vcount && i > c->vregs[src].last_use)
                        c->vregs[src].last_use = i;
                }
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            }
            case IR_MAP_NEW: case IR_MAP_TMPL:
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_MAP_SET:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if (in->c >= 0 && i > c->vregs[in->c].last_use)
                    c->vregs[in->c].last_use = i;
                break;
            case IR_MAP_GET: case IR_MAP_HAS:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            case IR_MAP_DEL:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->b >= 0 && i > c->vregs[in->b].last_use)
                    c->vregs[in->b].last_use = i;
                break;
            case IR_MAP_KEYS: case IR_MAP_VALS:
                if (in->a >= 0 && i > c->vregs[in->a].last_use)
                    c->vregs[in->a].last_use = i;
                if (in->c >= 0 && i < c->vregs[in->c].def)
                    c->vregs[in->c].def = i;
                break;
            default:
                break;
        }
    }
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (vr->def == 0x3fffffff) vr->def = 0;
        if (vr->last_use < vr->def) vr->last_use = vr->def;
    }
}

static int alloc_registers(Ctx *c) {
    int order[SJIT_MAX_VREGS];
    int n = 0;
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (is_box_type(vr->type)) {
            vr->loc = LOC_BOX;
        } else if (vr->type == VAL_STR || vr->is_cap) {
            /* Owned string locals and temps, and every capture cell (scalar
               captures included), stay in their own zero-initialised frame
               slot.  Temps: register reuse would make the error epilogue's
               cleanup of not-yet-defined temps alias a live value.  Locals /
               captures: the U1b abort settle walks the dead frame by offset
               after a helper longjmp (registers are restored by longjmp), so
               their cells must live in memory. */
            vr->loc = LOC_SLOT;
        } else {
            order[n++] = v;
        }
    }
    /* insertion sort by interval start (locals first, then by def) */
    for (int i = 1; i < n; i++) {
        int key = order[i], j = i - 1;
        while (j >= 0 && c->vregs[order[j]].def > c->vregs[key].def) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }
    int reg_end[5] = { -1, -1, -1, -1, -1 };
    for (int i = 0; i < n; i++) {
        VReg *vr = &c->vregs[order[i]];
        int chosen = -1;
        for (int r = 0; r < 5; r++) {
            if (reg_end[r] < vr->def) {
                /* free at this point (end strictly before start) */
                if (chosen < 0 || reg_end[r] < reg_end[chosen]) chosen = r;
            }
        }
        if (chosen >= 0) {
            vr->loc = LOC_REG;
            vr->reg = gprs[chosen];
            reg_end[chosen] = vr->last_use;
        } else {
            vr->loc = LOC_SLOT;
        }
    }
    return 1;
}

/* ── Codegen ──────────────────────────────────────────────────────────────── */

typedef struct Cg {
    Ctx *c;
    SjitAsm *a;
    int ex_off, status_off, scratch_off, catargs_off, frame_size;
    int ep_ok, ep_err, ep_common;
    BloomValue *tmpl;    /* out->templates (stable heap array, NULL if none) */
    int label_base;      /* asm label id for IR label 0 (allocated after epilogue labels) */
} Cg;

static void load_v(Cg *g, int v, int dstreg) {
    VReg *vr = &g->c->vregs[v];
    if (vr->loc == LOC_REG) sjit_asm_mov_rr(g->a, dstreg, vr->reg);
    else sjit_asm_load(g->a, dstreg, JIT_RBP, -1, 0, vr->off);
}

static void store_v(Cg *g, int v, int srcreg) {
    VReg *vr = &g->c->vregs[v];
    if (vr->loc == LOC_REG) sjit_asm_mov_rr(g->a, vr->reg, srcreg);
    else sjit_asm_store(g->a, JIT_RBP, -1, 0, vr->off, srcreg);
}

static void lea_box(Cg *g, int v, int dstreg) {
    VReg *vr = &g->c->vregs[v];
    sjit_asm_lea(g->a, dstreg, JIT_RBP, vr->off);
}

static void load_ex(Cg *g, int reg) {
    sjit_asm_load(g->a, reg, JIT_RBP, -1, 0, g->ex_off);
}

/* Zero a vreg location (slot or register). */
static void zero_v(Cg *g, int v) {
    VReg *vr = &g->c->vregs[v];
    if (vr->loc == LOC_REG) {
        sjit_asm_mov_imm32(g->a, vr->reg, 0);
    } else {
        sjit_asm_mov_imm32(g->a, JIT_RAX, 0);
        sjit_asm_store(g->a, JIT_RBP, -1, 0, vr->off, JIT_RAX);
    }
}

/* Mark a box as VAL_NONE in place (type is the first 4 bytes of BloomValue).
   value_drop() ignores VAL_NONE and reads no other field, so clearing the tag
   is equivalent to the old sjit_rt_zero_val() call without crossing a helper
   call.  sizeof(BloomValue) bytes remain reserved for the box. */
static void clear_box_off(Cg *g, int off) {
    sjit_asm_mov_imm32(g->a, JIT_RAX, (uint32_t)VAL_NONE);
    sjit_asm_store32(g->a, JIT_RBP, off, JIT_RAX);
}

static void clear_box(Cg *g, int v) {
    clear_box_off(g, g->c->vregs[v].off);
}

/* Release an owned temporary after its last use (skips constants and locals)
   and clear its location so the error epilogue will not release it twice. */
static void release_temp(Cg *g, int v) {
    if (v < 0) return;
    VReg *vr = &g->c->vregs[v];
    if (vr->is_const || vr->is_local) return;
    if (vr->type == VAL_STR) {
        load_v(g, v, JIT_RDI);
        sjit_asm_call_abs(g->a, (void *)bx_str_release);
        zero_v(g, v);
    } else if (is_box_type(vr->type)) {
        lea_box(g, v, JIT_RDI);
        sjit_asm_call_abs(g->a, (void *)sjit_rt_drop_val);
        clear_box(g, v);
    }
}

/* Ownership helper: a non-constant temporary whose value was moved into a
   list is cleared so the error epilogue / later cleanup cannot release it
   twice (for scalars this just zeroes a dead location). */
static void consume_temp(Cg *g, int v) {
    if (v < 0) return;
    VReg *vr = &g->c->vregs[v];
    if (vr->is_const || vr->is_local) return;
    zero_v(g, v);
}

/* Check a runtime helper's return code in eax (0 = ok).  Nonzero records the
   IR op's line/column in ex and jumps to the cold error epilogue, which
   releases every temporary still owned (operands of the failing op). */
static void cg_check_rc(Cg *g, IrIns *in) {
    SjitAsm *a = g->a;
    sjit_asm_test_rr(a, JIT_RAX, JIT_RAX);
    int ok = sjit_asm_label(a);
    sjit_asm_jcc(a, JIT_CC_E, ok);
    load_ex(g, JIT_RAX);
    sjit_asm_mov_imm32(a, JIT_RCX, (uint32_t)in->line);
    sjit_asm_store32(a, JIT_RAX, (int32_t)offsetof(SjitExec, err_line), JIT_RCX);
    sjit_asm_mov_imm32(a, JIT_RCX, (uint32_t)in->col);
    sjit_asm_store32(a, JIT_RAX, (int32_t)offsetof(SjitExec, err_col), JIT_RCX);
    sjit_asm_jmp(a, g->ep_err);
    sjit_asm_bind(a, ok);
}

/* Polish 4: raise a runtime error with an exact VM message and the IR op's
   line/column, then jump to the cold error epilogue.  Only caller-saved
   registers are touched; live values sit in callee-saved regs/stack slots. */
static void cg_rt_error(Cg *g, IrIns *in, const char *msg) {
    SjitAsm *a = g->a;
    load_ex(g, JIT_RDI);
    sjit_asm_mov_imm64(a, JIT_RSI, (uint64_t)(uintptr_t)msg);
    sjit_asm_call_abs(a, (void *)sjit_rt_set_err);
    load_ex(g, JIT_RAX);
    sjit_asm_mov_imm32(a, JIT_RCX, (uint32_t)in->line);
    sjit_asm_store32(a, JIT_RAX, (int32_t)offsetof(SjitExec, err_line), JIT_RCX);
    sjit_asm_mov_imm32(a, JIT_RCX, (uint32_t)in->col);
    sjit_asm_store32(a, JIT_RAX, (int32_t)offsetof(SjitExec, err_col), JIT_RCX);
    sjit_asm_jmp(a, g->ep_err);
}

/* Move the payload a list helper wrote to the shared scratch box into vreg v
   (ownership of a returned string moves with the pointer). */
static void cg_take_scratch(Cg *g, int v) {
    if (g->c->vregs[v].type == VAL_BOOL) {
        /* val_bool() only writes 4 bytes; zero-extend so upper union garbage
           cannot make false look true (same fix as the bool-arg prologue). */
        sjit_asm_load32(g->a, JIT_RAX, JIT_RBP, -1, 0, g->scratch_off + 8);
    } else {
        sjit_asm_load(g->a, JIT_RAX, JIT_RBP, -1, 0, g->scratch_off + 8);
    }
    store_v(g, v, JIT_RAX);
}

static int cg_sizeof_bloomvalue(void) { return (int)sizeof(BloomValue); }

static int cg_map_len_off(void) {
    BloomValue v;
    memset(&v, 0, sizeof v);
    return (int)((char *)&v.map.len - (char *)&v);
}

static void cg_copy_box_to_ex(Cg *g, int v, int exreg) {
    /* copy sizeof(BloomValue) bytes from box to [exreg + off(ret)] */
    int ret_off = (int)offsetof(SjitExec, ret);
    int n = cg_sizeof_bloomvalue() / 8;
    for (int k = 0; k < n; k++) {
        sjit_asm_load(g->a, JIT_RCX, JIT_RBP, -1, 0,
                      g->c->vregs[v].off + k * 8);
        sjit_asm_store(g->a, exreg, -1, 0, ret_off + k * 8, JIT_RCX);
    }
}

/* Inline unsigned byte-compare loop for string ==/!=/order ops.
   Leaves -1/0/1 in RAX.  Uses R8, R9, RAX, RCX as scratch. */
static void cg_str_cmp(Cg *g, int a, int b) {
    load_v(g, a, JIT_R8);
    load_v(g, b, JIT_R9);
    int loop = sjit_asm_label(g->a);
    int diff = sjit_asm_label(g->a);
    int same = sjit_asm_label(g->a);
    int done = sjit_asm_label(g->a);
    sjit_asm_bind(g->a, loop);
    sjit_asm_load_u8(g->a, JIT_RAX, JIT_R8, -1);   /* movzx eax, byte [r8] */
    sjit_asm_load_u8(g->a, JIT_RCX, JIT_R9, -1);
    sjit_asm_cmp_rr(g->a, JIT_RAX, JIT_RCX);
    sjit_asm_jcc(g->a, JIT_CC_NE, diff);
    sjit_asm_test_rr(g->a, JIT_RAX, JIT_RAX);
    sjit_asm_jcc(g->a, JIT_CC_E, same);
    sjit_asm_add_imm8(g->a, JIT_R8, 1);
    sjit_asm_add_imm8(g->a, JIT_R9, 1);
    sjit_asm_jmp(g->a, loop);
    sjit_asm_bind(g->a, diff);
    sjit_asm_sub_rr(g->a, JIT_RAX, JIT_RCX);
    sjit_asm_jmp(g->a, done);
    sjit_asm_bind(g->a, same);
    sjit_asm_mov_imm32(g->a, JIT_RAX, 0);
    sjit_asm_bind(g->a, done);
}

static JitCond cmp_cc(uint8_t irop) {
    switch (irop) {
        case IR_EQ: return JIT_CC_E;
        case IR_NE: return JIT_CC_NE;
        case IR_LT: return JIT_CC_L;
        case IR_GT: return JIT_CC_G;
        case IR_LE: return JIT_CC_LE;
        default:    return JIT_CC_GE;
    }
}

static void cg_cond_from_rax(Cg *g, uint8_t irop) {
    /* setcc al; movzx eax, al */
    sjit_asm_setcc(g->a, cmp_cc(irop), JIT_RAX);
    sjit_asm_movzx_r8(g->a, JIT_RAX, JIT_RAX);
}

static int cg_compile(Ctx *c, SjitSpec *out) {
    Cg g;
    memset(&g, 0, sizeof(g));
    g.c = c;
    g.tmpl = out->templates;
    SjitAsm as;
    sjit_asm_init(&as);
    g.a = &as;

    compute_intervals(c);
    alloc_registers(c);

    /* Frame layout:
       [rbp-8..-40] saved rbx, r12..r15; slots start at rbp-48. */
    int cursor = 8;                 /* bytes already used below rbp-40 */
#define NEXT_SLOT()     (cursor += 8, -(40 + cursor))
#define NEXT_BOX()      (cursor += (int)sizeof(BloomValue), -(40 + cursor))
    g.ex_off = NEXT_SLOT();
    g.status_off = NEXT_SLOT();
    g.scratch_off = NEXT_BOX();
    g.catargs_off = (cursor += 8 * 8, -(40 + cursor));   /* IR_CATN arg array */
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (vr->loc == LOC_SLOT) vr->off = NEXT_SLOT();
        else if (vr->loc == LOC_BOX) vr->off = NEXT_BOX();
    }
    if (cursor > SJIT_MAX_FRAME) return 0;
    /* U1b: count owned frame cells (same predicate as the descriptor build
       below); a body with more cells than run_spec's abort snapshot array
       declines to the VM. */
    int ns_owned = 0;
    for (int v = 0; v < c->vcount; v++) {
        const VReg *vr = &c->vregs[v];
        if (vr->is_const) continue;
        if (vr->loc == LOC_BOX || vr->type == VAL_STR || vr->is_cap) ns_owned++;
    }
    if (ns_owned > SJIT_MAX_ABORT_SLOTS) { sjit_asm_free(&as); return 0; }
    int frame = (cursor + 15) & ~15;
    frame += 8;                     /* rsp must be 0 mod 16 at a call */
    g.frame_size = frame;

    int ep_ok = sjit_asm_label(&as);
    int ep_err = sjit_asm_label(&as);
    int ep_common = sjit_asm_label(&as);
    g.ep_ok = ep_ok; g.ep_err = ep_err; g.ep_common = ep_common;

    /* IR labels live in their own namespace (c->next_label ids); map each
       to a fresh assembler label so they cannot alias the epilogue labels
       (or labels allocated later by cg_str_cmp). */
    if (c->next_label > 4096) { sjit_asm_free(&as); return 0; }
    g.label_base = as.label_count;
    for (int li = 0; li < c->next_label; li++) sjit_asm_label(&as);

    /* ── Prologue ── */
    sjit_asm_push(&as, JIT_RBP);
    sjit_asm_mov_rr(&as, JIT_RBP, JIT_RSP);
    sjit_asm_push(&as, JIT_RBX);
    sjit_asm_push(&as, JIT_R12);
    sjit_asm_push(&as, JIT_R13);
    sjit_asm_push(&as, JIT_R14);
    sjit_asm_push(&as, JIT_R15);
    if (frame > 0) {
        sjit_asm_mov_imm32(&as, JIT_RAX, (uint32_t)frame);
        sjit_asm_sub_rr(&as, JIT_RSP, JIT_RAX);
    }
    sjit_asm_store(&as, JIT_RBP, -1, 0, g.ex_off, JIT_RDI);
    /* U1b: record the frame base for the run_spec abort settle (RDI still
       holds ex). */
    sjit_asm_store(&as, JIT_RDI, -1, 0, (int)offsetof(SjitExec, frame_base),
                   JIT_RBP);

    /* Shared scratch BloomValue for list/map helpers that return a value. */
    clear_box_off(&g, g.scratch_off);

    /* Locals: initialise every local, then load parameters from ex->args. */
    for (int li = 0; li < c->nlocals; li++) {
        int lv = c->locals[li];
        VReg *vr = &c->vregs[lv];
        if (vr->loc == LOC_BOX) {
            clear_box(&g, lv);
        } else {
            sjit_asm_mov_imm32(&as, JIT_RAX, 0);
            store_v(&g, lv, JIT_RAX);
        }
    }
    /* parameter vregs (see sjit_compile_spec); Stage 5b VAL_FUNC params have
       no value local (param_local[pi] < 0) and only feed inlined calls. */
    for (int pi = 0; pi < out->pcount; pi++) {
        int lv = c->param_local[pi];
        if (lv < 0) continue;
        VReg *vr = &c->vregs[lv];
        load_ex(&g, JIT_RAX);
        sjit_asm_load(&as, JIT_RAX, JIT_RAX, -1, 0, (int)offsetof(SjitExec, args));
        if (vr->type == VAL_BOOL) {
            /* val_bool() only writes v.b (4 bytes); the rest of the union
               is uninitialised, so a 64-bit load would pick up garbage in
               the upper half and make false test as true.  Load 32 bits
               (zero-extended by mov) so the local holds a clean 0/1. */
            sjit_asm_load32(&as, JIT_RAX, JIT_RAX, -1, 0,
                            pi * (int)sizeof(BloomValue) + 8);
        } else {
            sjit_asm_load(&as, JIT_RAX, JIT_RAX, -1, 0,
                          pi * (int)sizeof(BloomValue) + 8);
        }
        store_v(&g, lv, JIT_RAX);
        if (vr->type == VAL_STR) {           /* own a reference to the arg */
            load_v(&g, lv, JIT_RDI);
            sjit_asm_call_abs(&as, (void *)bx_str_retain);
        }
    }

    /* Stage 5c: capture cells.  The runtime validated every captured binding
       on entry and put a snapshot clone in ex->caps[k]; load each cell from
       it (strings retain a new reference, lists/maps are cloned by refcount,
       scalars copied).  State is only read, never revalidated here. */
    if (c->cap_count > 0) {
        int bsz = (int)sizeof(BloomValue);
        for (int k = 0; k < c->cap_count; k++) {
            int lv = c->caps[k].local;
            uint8_t ct = c->caps[k].type;
            load_ex(&g, JIT_RAX);
            sjit_asm_load(&as, JIT_RAX, JIT_RAX, -1, 0,
                          (int)offsetof(SjitExec, caps));
            if (is_box_type(ct)) {
                lea_box(&g, lv, JIT_RDI);
                sjit_asm_lea(&as, JIT_RSI, JIT_RAX, k * bsz);
                sjit_asm_call_abs(&as, (void *)sjit_rt_clone_list);
            } else {
                if (ct == VAL_BOOL)
                    sjit_asm_load32(&as, JIT_RAX, JIT_RAX, -1, 0, k * bsz + 8);
                else
                    sjit_asm_load(&as, JIT_RAX, JIT_RAX, -1, 0, k * bsz + 8);
                store_v(&g, lv, JIT_RAX);
                if (ct == VAL_STR) {
                    load_v(&g, lv, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)bx_str_retain);
                }
            }
        }
    }

    /* Owned temporaries: zero every string slot/register and list box so the
       error epilogue can safely release whatever is still live. */
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (vr->is_local || vr->is_const) continue;
        if (vr->type == VAL_STR) {
            zero_v(&g, v);
        } else if (is_box_type(vr->type)) {
            clear_box(&g, v);
        }
    }

    /* ── Body ── */
    for (int i = 0; i < c->icount; i++) {
        IrIns *in = &c->ins[i];
        switch (in->op) {
            case IR_PARAM: break;
            case IR_CONST:
                sjit_asm_mov_imm64(&as, JIT_RAX, in->imm);
                store_v(&g, in->c, JIT_RAX);
                break;
            case IR_LOAD: {
                VReg *src = &c->vregs[in->a];
                if (is_box_type(src->type)) {
                    lea_box(&g, in->c, JIT_RDI);
                    lea_box(&g, in->a, JIT_RSI);
                    sjit_asm_call_abs(&as, (void *)sjit_rt_clone_list);
                } else if (src->type == VAL_STR) {
                    load_v(&g, in->a, JIT_RAX);
                    store_v(&g, in->c, JIT_RAX);
                    load_v(&g, in->c, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)bx_str_retain);
                } else {
                    load_v(&g, in->a, JIT_RAX);
                    store_v(&g, in->c, JIT_RAX);
                }
                break;
            }
            case IR_SETLOCAL: {
                int lv = in->c;
                VReg *dst = &c->vregs[lv];
                if (dst->type == VAL_STR) {
                    load_v(&g, lv, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)bx_str_release);
                    load_v(&g, in->a, JIT_RAX);
                    store_v(&g, lv, JIT_RAX);
                    /* ownership moves from the temp to the local */
                    if (!c->vregs[in->a].is_const && !c->vregs[in->a].is_local)
                        zero_v(&g, in->a);
                } else if (is_box_type(dst->type)) {
                    lea_box(&g, lv, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)sjit_rt_drop_val);
                    int n = cg_sizeof_bloomvalue() / 8;
                    for (int k = 0; k < n; k++) {
                        sjit_asm_load(&as, JIT_RAX, JIT_RBP, -1, 0,
                                      c->vregs[in->a].off + k * 8);
                        sjit_asm_store(&as, JIT_RBP, -1, 0,
                                       dst->off + k * 8, JIT_RAX);
                    }
                    if (!c->vregs[in->a].is_const && !c->vregs[in->a].is_local) {
                        clear_box(&g, in->a);
                    }
                } else {
                    load_v(&g, in->a, JIT_RAX);
                    store_v(&g, lv, JIT_RAX);
                }
                break;
            }
            case IR_RELEASE:
                release_temp(&g, in->a);
                break;
            case IR_CAT:
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_concat);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            case IR_IADD: case IR_ISUB: {
                load_v(&g, in->a, JIT_RAX);
                load_v(&g, in->b, JIT_RCX);
                if (in->op == IR_IADD) sjit_asm_add_rr(&as, JIT_RAX, JIT_RCX);
                else sjit_asm_sub_rr(&as, JIT_RAX, JIT_RCX);
                int ok = sjit_asm_label(&as);
                sjit_asm_jcc(&as, JIT_CC_NO, ok);
                cg_rt_error(&g, in, in->op == IR_IADD
                                          ? "integer overflow in addition"
                                          : "integer overflow in subtraction");
                sjit_asm_bind(&as, ok);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_IMUL: {
                load_v(&g, in->a, JIT_RAX);
                load_v(&g, in->b, JIT_RCX);
                sjit_asm_imul_rr(&as, JIT_RAX, JIT_RCX);
                int ok = sjit_asm_label(&as);
                sjit_asm_jcc(&as, JIT_CC_NO, ok);
                cg_rt_error(&g, in, "integer overflow in multiplication");
                sjit_asm_bind(&as, ok);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_IDIV: case IR_IMOD: {
                load_v(&g, in->a, JIT_RAX);
                load_v(&g, in->b, JIT_RCX);
                int nz = sjit_asm_label(&as);
                sjit_asm_test_rr(&as, JIT_RCX, JIT_RCX);
                sjit_asm_jcc(&as, JIT_CC_NE, nz);
                cg_rt_error(&g, in, in->op == IR_IDIV ? "division by zero"
                                                      : "modulo by zero");
                sjit_asm_bind(&as, nz);
                /* INT64_MIN / -1 (and % -1) overflows; trap before idiv. */
                int dodiv = sjit_asm_label(&as);
                sjit_asm_mov_imm64(&as, JIT_RDX, 0x8000000000000000ULL);
                sjit_asm_cmp_rr(&as, JIT_RAX, JIT_RDX);
                sjit_asm_jcc(&as, JIT_CC_NE, dodiv);
                sjit_asm_cmp_imm8(&as, JIT_RCX, -1);
                sjit_asm_jcc(&as, JIT_CC_NE, dodiv);
                cg_rt_error(&g, in, in->op == IR_IDIV
                                          ? "integer overflow in division"
                                          : "integer overflow in modulo");
                sjit_asm_bind(&as, dodiv);
                sjit_asm_cqo(&as);
                sjit_asm_idiv_r(&as, JIT_RCX);
                if (in->op == IR_IMOD)
                    sjit_asm_mov_rr(&as, JIT_RAX, JIT_RDX);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_ITOF: {
                load_v(&g, in->a, JIT_RAX);
                sjit_asm_cvtsi2sd(&as, JIT_XMM0, JIT_RAX);
                sjit_asm_movq_gpr_xmm(&as, JIT_RAX, JIT_XMM0);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: {
                load_v(&g, in->a, JIT_RAX);
                load_v(&g, in->b, JIT_RCX);
                if (in->op == IR_FDIV) {
                    /* IEEE +0.0 and -0.0 both compare == 0.0 in the VM and
                       raise "division by zero"; bits<<1 == 0 catches both. */
                    sjit_asm_mov_rr(&as, JIT_RDX, JIT_RCX);
                    sjit_asm_shl_imm8(&as, JIT_RDX, 1);
                    int nz = sjit_asm_label(&as);
                    sjit_asm_test_rr(&as, JIT_RDX, JIT_RDX);
                    sjit_asm_jcc(&as, JIT_CC_NE, nz);
                    cg_rt_error(&g, in, "division by zero");
                    sjit_asm_bind(&as, nz);
                }
                sjit_asm_movq_xmm_gpr(&as, JIT_XMM0, JIT_RAX);
                sjit_asm_movq_xmm_gpr(&as, JIT_XMM1, JIT_RCX);
                if (in->op == IR_FADD) sjit_asm_addsd(&as, JIT_XMM0, JIT_XMM1);
                else if (in->op == IR_FSUB) sjit_asm_subsd(&as, JIT_XMM0, JIT_XMM1);
                else if (in->op == IR_FMUL) sjit_asm_mulsd(&as, JIT_XMM0, JIT_XMM1);
                else sjit_asm_divsd(&as, JIT_XMM0, JIT_XMM1);
                sjit_asm_movq_gpr_xmm(&as, JIT_RAX, JIT_XMM0);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_INEG: {
                load_v(&g, in->a, JIT_RAX);
                sjit_asm_neg_r(&as, JIT_RAX);
                int ok = sjit_asm_label(&as);
                sjit_asm_jcc(&as, JIT_CC_NO, ok);
                cg_rt_error(&g, in, "integer overflow in unary '-'");
                sjit_asm_bind(&as, ok);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_FNEG: {
                load_v(&g, in->a, JIT_RAX);
                sjit_asm_mov_imm64(&as, JIT_RCX, 0x8000000000000000ULL);
                sjit_asm_xor_rr(&as, JIT_RAX, JIT_RCX);
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_CATN: {
                int start = in->a, cnt = in->b;
                for (int k = 0; k < cnt; k++) {
                    int ov = c->cat_pool[start + k];
                    load_v(&g, ov, JIT_RAX);
                    sjit_asm_store(&as, JIT_RBP, -1, 0,
                                   g.catargs_off + 8 * k, JIT_RAX);
                }
                sjit_asm_lea(&as, JIT_RDI, JIT_RBP, g.catargs_off);
                sjit_asm_mov_imm64(&as, JIT_RSI, (uint64_t)cnt);
                sjit_asm_call_abs(&as, (void *)sjit_rt_concat_n);
                store_v(&g, in->c, JIT_RAX);
                for (int k = 0; k < cnt; k++)
                    release_temp(&g, c->cat_pool[start + k]);
                break;
            }
            case IR_EQ: case IR_NE: case IR_LT: case IR_GT:
            case IR_LE: case IR_GE: {
                uint8_t ta = c->vregs[in->a].type;
                uint8_t tb = c->vregs[in->b].type;
                if (ta == VAL_STR || tb == VAL_STR) {
                    cg_str_cmp(&g, in->a, in->b);
                    cg_cond_from_rax(&g, in->op);
                    store_v(&g, in->c, JIT_RAX);
                    release_temp(&g, in->a);
                    release_temp(&g, in->b);
                } else if (ta == VAL_FLOAT && tb == VAL_FLOAT) {
                    /* SSE compare: ucomisd sets ZF/PF/CF; orderly results
                       match num_cmp and unordered (PF=1) is false for every
                       ordering/equality except `!=`, like the VM. */
                    load_v(&g, in->a, JIT_RAX);
                    load_v(&g, in->b, JIT_RCX);
                    sjit_asm_movq_xmm_gpr(&as, JIT_XMM0, JIT_RAX);
                    sjit_asm_movq_xmm_gpr(&as, JIT_XMM1, JIT_RCX);
                    sjit_asm_ucomisd(&as, JIT_XMM0, JIT_XMM1);
                    JitCond c1, c2;
                    int use_and = 1;
                    switch (in->op) {
                        case IR_EQ: c1 = JIT_CC_E;  c2 = JIT_CC_NP; break;
                        case IR_NE: c1 = JIT_CC_NE; c2 = JIT_CC_P; use_and = 0; break;
                        case IR_LT: c1 = JIT_CC_B;  c2 = JIT_CC_NP; break;
                        case IR_GT: c1 = JIT_CC_A;  c2 = JIT_CC_NP; break;
                        case IR_LE: c1 = JIT_CC_BE; c2 = JIT_CC_NP; break;
                        default:    c1 = JIT_CC_AE; c2 = JIT_CC_NP; break;
                    }
                    sjit_asm_setcc(&as, c1, JIT_RAX);
                    sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    sjit_asm_setcc(&as, c2, JIT_RCX);
                    sjit_asm_movzx_r8(&as, JIT_RCX, JIT_RCX);
                    if (use_and) sjit_asm_and_rr(&as, JIT_RAX, JIT_RCX);
                    else sjit_asm_or_rr(&as, JIT_RAX, JIT_RCX);
                    store_v(&g, in->c, JIT_RAX);
                } else if (ta == VAL_FLOAT || tb == VAL_FLOAT) {
                    /* Mixed int/float: runtime helper does the exact
                       int64-vs-double comparison (returns -1/0/1, 2=NaN). */
                    load_v(&g, in->a, JIT_RDI);
                    sjit_asm_mov_imm32(&as, JIT_RSI, ta == VAL_FLOAT ? 1 : 0);
                    load_v(&g, in->b, JIT_RDX);
                    sjit_asm_mov_imm32(&as, JIT_RCX, tb == VAL_FLOAT ? 1 : 0);
                    sjit_asm_call_abs(&as, (void *)sjit_rt_num_cmp);
                    if (in->op == IR_EQ) {
                        sjit_asm_cmp_imm8(&as, JIT_RAX, 0);
                        sjit_asm_setcc(&as, JIT_CC_E, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    } else if (in->op == IR_NE) {
                        sjit_asm_cmp_imm8(&as, JIT_RAX, 0);
                        sjit_asm_setcc(&as, JIT_CC_NE, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    } else if (in->op == IR_LT) {
                        sjit_asm_cmp_imm8(&as, JIT_RAX, -1);
                        sjit_asm_setcc(&as, JIT_CC_E, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    } else if (in->op == IR_GT) {
                        sjit_asm_cmp_imm8(&as, JIT_RAX, 1);
                        sjit_asm_setcc(&as, JIT_CC_E, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    } else if (in->op == IR_LE) {
                        sjit_asm_cmp_imm8(&as, JIT_RAX, 0);
                        sjit_asm_setcc(&as, JIT_CC_LE, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                    } else {
                        /* GE is true for result 0 or 1 only (not 2 = NaN). */
                        sjit_asm_mov_rr(&as, JIT_RDX, JIT_RAX);
                        sjit_asm_cmp_imm8(&as, JIT_RDX, 0);
                        sjit_asm_setcc(&as, JIT_CC_GE, JIT_RAX);
                        sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                        sjit_asm_cmp_imm8(&as, JIT_RDX, 2);
                        sjit_asm_setcc(&as, JIT_CC_NE, JIT_RCX);
                        sjit_asm_movzx_r8(&as, JIT_RCX, JIT_RCX);
                        sjit_asm_and_rr(&as, JIT_RAX, JIT_RCX);
                    }
                    store_v(&g, in->c, JIT_RAX);
                } else { /* bool ==/!= and int comparisons */
                    load_v(&g, in->a, JIT_RAX);
                    load_v(&g, in->b, JIT_RCX);
                    sjit_asm_cmp_rr(&as, JIT_RAX, JIT_RCX);
                    cg_cond_from_rax(&g, in->op);
                    store_v(&g, in->c, JIT_RAX);
                }
                break;
            }
            case IR_LEN:
                if (c->vregs[in->a].type == VAL_LIST) {
                    lea_box(&g, in->a, JIT_RAX);
                    sjit_asm_load32(&as, JIT_RAX, JIT_RAX, -1, 0,
                                    (int)offsetof(BloomValue, list.len));
                    store_v(&g, in->c, JIT_RAX);
                    release_temp(&g, in->a);
                } else if (c->vregs[in->a].type == VAL_MAP) {
                    lea_box(&g, in->a, JIT_RAX);
                    sjit_asm_load32(&as, JIT_RAX, JIT_RAX, -1, 0,
                                    cg_map_len_off());
                    store_v(&g, in->c, JIT_RAX);
                    release_temp(&g, in->a);
                } else {
                    load_v(&g, in->a, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)sjit_rt_len_str);
                    store_v(&g, in->c, JIT_RAX);
                    release_temp(&g, in->a);
                }
                break;
            case IR_NOT:
                load_v(&g, in->a, JIT_RAX);
                sjit_asm_cmp_imm8(&as, JIT_RAX, 0);
                sjit_asm_setcc(&as, JIT_CC_E, JIT_RAX);
                sjit_asm_movzx_r8(&as, JIT_RAX, JIT_RAX);
                store_v(&g, in->c, JIT_RAX);
                break;
            case IR_MOV:            /* Polish 2: bool result of and/or */
                load_v(&g, in->a, JIT_RAX);
                store_v(&g, in->c, JIT_RAX);
                break;
            case IR_FROM: {
                uint8_t t = c->vregs[in->a].type;
                if (t == VAL_FLOAT) {
                    load_v(&g, in->a, JIT_RAX);
                    sjit_asm_movq_xmm_gpr(&as, JIT_XMM0, JIT_RAX);
                    sjit_asm_call_abs(&as, (void *)sjit_rt_from_float);
                } else {
                    load_v(&g, in->a, JIT_RDI);
                    sjit_asm_call_abs(&as, (void *)(t == VAL_BOOL
                                        ? (void *)sjit_rt_from_bool
                                        : (void *)sjit_rt_from_int));
                }
                store_v(&g, in->c, JIT_RAX);
                break;
            }
            case IR_UPPER: case IR_LOWER: case IR_TRIM: {
                void *fn = in->op == IR_UPPER ? (void *)sjit_rt_upper :
                           in->op == IR_LOWER ? (void *)sjit_rt_lower :
                                                (void *)sjit_rt_trim;
                load_v(&g, in->a, JIT_RDI);
                sjit_asm_call_abs(&as, fn);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                break;
            }
            case IR_STARTS: case IR_ENDS: case IR_HAS: case IR_INDEX: {
                void *fn = in->op == IR_STARTS ? (void *)sjit_rt_starts_with :
                           in->op == IR_ENDS ? (void *)sjit_rt_ends_with :
                           in->op == IR_HAS ? (void *)sjit_rt_has :
                                              (void *)sjit_rt_index;
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_call_abs(&as, fn);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            }
            case IR_REPEAT: {
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                load_ex(&g, JIT_RDX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_repeat);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                /* NULL result = runtime error; record the op's position. */
                load_v(&g, in->c, JIT_RAX);
                sjit_asm_test_rr(&as, JIT_RAX, JIT_RAX);
                int ok_label = sjit_asm_label(&as);
                sjit_asm_jcc(&as, JIT_CC_NE, ok_label);
                load_ex(&g, JIT_RAX);
                sjit_asm_mov_imm32(&as, JIT_RCX, (uint32_t)in->line);
                sjit_asm_store32(&as, JIT_RAX, (int32_t)offsetof(SjitExec, err_line), JIT_RCX);
                sjit_asm_mov_imm32(&as, JIT_RCX, (uint32_t)in->col);
                sjit_asm_store32(&as, JIT_RAX, (int32_t)offsetof(SjitExec, err_col), JIT_RCX);
                sjit_asm_jmp(&as, ep_err);
                sjit_asm_bind(&as, ok_label);
                break;
            }
            case IR_REPLACE: {
                int d = (int)in->imm;
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                load_v(&g, d, JIT_RDX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_replace);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                release_temp(&g, d);
                break;
            }
            case IR_SPLIT:
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                lea_box(&g, in->c, JIT_RDX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_split);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            case IR_JOIN:
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_join);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            case IR_LIST_NEW: {
                lea_box(&g, in->c, JIT_RDI);
                sjit_asm_mov_imm64(&as, JIT_RSI, in->imm);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_new);
                break;
            }
            case IR_LIST_SET: {
                VReg *ev = &c->vregs[in->b];
                lea_box(&g, in->a, JIT_RDI);
                sjit_asm_mov_imm64(&as, JIT_RSI, in->imm);
                sjit_asm_mov_imm64(&as, JIT_RDX, (uint64_t)ev->type);
                load_v(&g, in->b, JIT_RCX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_set);
                consume_temp(&g, in->b);
                break;
            }
            case IR_LIST_GET: {
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_lea(&as, JIT_RDX, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_get);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            }
            case IR_STR_GET: {
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_lea(&as, JIT_RDX, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_str_get);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                break;
            }
            case IR_STR_BYTES: {
                load_v(&g, in->a, JIT_RDI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_str_bytes);
                store_v(&g, in->c, JIT_RAX);
                release_temp(&g, in->a);
                break;
            }
            case IR_STR_CHAR: {
                load_v(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_lea(&as, JIT_RDX, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_str_char);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            }
            case IR_LIST_WRITE: {
                VReg *vv = &c->vregs[in->c];
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_mov_imm64(&as, JIT_RDX, (uint64_t)vv->type);
                load_v(&g, in->c, JIT_RCX);
                load_ex(&g, JIT_R8);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_write);
                cg_check_rc(&g, in);
                consume_temp(&g, in->c);
                release_temp(&g, in->b);
                break;
            }
            case IR_LIST_PUSH: {
                VReg *vv = &c->vregs[in->b];
                lea_box(&g, in->a, JIT_RDI);
                sjit_asm_mov_imm64(&as, JIT_RSI, (uint64_t)vv->type);
                load_v(&g, in->b, JIT_RDX);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_push);
                cg_check_rc(&g, in);
                consume_temp(&g, in->b);
                break;
            }
            case IR_LIST_POP: {
                lea_box(&g, in->a, JIT_RDI);
                sjit_asm_lea(&as, JIT_RSI, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RDX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_pop);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                break;
            }
            case IR_LIST_SORT: {
                lea_box(&g, in->a, JIT_RDI);
                load_ex(&g, JIT_RSI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_sort);
                cg_check_rc(&g, in);
                break;
            }
            case IR_LIST_FIRST: case IR_LIST_LAST: {
                lea_box(&g, in->a, JIT_RDI);
                sjit_asm_lea(&as, JIT_RSI, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RDX);
                sjit_asm_call_abs(&as, in->op == IR_LIST_FIRST
                                        ? (void *)sjit_rt_list_first
                                        : (void *)sjit_rt_list_last);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                release_temp(&g, in->a);
                break;
            }
            case IR_LIST_SLICE: {
                int d = (int)in->imm;
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                load_v(&g, d, JIT_RDX);
                lea_box(&g, in->c, JIT_RCX);
                load_ex(&g, JIT_R8);
                sjit_asm_call_abs(&as, (void *)sjit_rt_list_slice);
                cg_check_rc(&g, in);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                release_temp(&g, d);
                break;
            }
            case IR_LIST_MERGE: case IR_MAP_MERGE: {
                lea_box(&g, in->a, JIT_RDI);
                lea_box(&g, in->b, JIT_RSI);
                lea_box(&g, in->c, JIT_RDX);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, in->op == IR_LIST_MERGE
                                        ? (void *)sjit_rt_list_merge
                                        : (void *)sjit_rt_map_merge);
                cg_check_rc(&g, in);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            }
            case IR_MAP_NEW:
                lea_box(&g, in->c, JIT_RDI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_map_new);
                break;
            case IR_MAP_TMPL: {
                /* Clone the compile-time template map: shares storage via
                   value_clone (refcount++); a later mutation COWs normally. */
                VReg *dstv = &c->vregs[in->c];
                if (!g.tmpl || in->imm >= (uint64_t)out->template_count) {
                    sjit_asm_free(&as);
                    return 0;
                }
                lea_box(&g, in->c, JIT_RDI);
                sjit_asm_mov_imm64(&as, JIT_RSI,
                                   (uint64_t)(uintptr_t)&g.tmpl[in->imm]);
                sjit_asm_call_abs(&as, (void *)sjit_rt_clone_list);
                (void)dstv;
                break;
            }
            case IR_MAP_SET:
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_mov_imm64(&as, JIT_RDX, (uint64_t)c->vregs[in->c].type);
                load_v(&g, in->c, JIT_RCX);
                load_ex(&g, JIT_R8);
                sjit_asm_call_abs(&as, (void *)sjit_rt_map_set);
                cg_check_rc(&g, in);
                release_temp(&g, in->b);
                release_temp(&g, in->c);
                break;
            case IR_MAP_GET: case IR_MAP_HAS: {
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                sjit_asm_lea(&as, JIT_RDX, JIT_RBP, g.scratch_off);
                load_ex(&g, JIT_RCX);
                sjit_asm_call_abs(&as, in->op == IR_MAP_GET
                                        ? (void *)sjit_rt_map_get
                                        : (void *)sjit_rt_map_has);
                cg_check_rc(&g, in);
                cg_take_scratch(&g, in->c);
                release_temp(&g, in->a);
                release_temp(&g, in->b);
                break;
            }
            case IR_MAP_DEL:
                lea_box(&g, in->a, JIT_RDI);
                load_v(&g, in->b, JIT_RSI);
                load_ex(&g, JIT_RDX);
                sjit_asm_call_abs(&as, (void *)sjit_rt_map_del);
                cg_check_rc(&g, in);
                release_temp(&g, in->b);
                break;
            case IR_MAP_KEYS: case IR_MAP_VALS:
                lea_box(&g, in->a, JIT_RDI);
                lea_box(&g, in->c, JIT_RSI);
                load_ex(&g, JIT_RDX);
                sjit_asm_call_abs(&as, in->op == IR_MAP_KEYS
                                        ? (void *)sjit_rt_map_keys
                                        : (void *)sjit_rt_map_vals);
                cg_check_rc(&g, in);
                release_temp(&g, in->a);
                break;
            case IR_RET: {
                uint8_t t = c->vregs[in->a].type;
                load_ex(&g, JIT_RAX);
                sjit_asm_mov_imm32(&as, JIT_RCX, (uint32_t)t);
                sjit_asm_store32(&as, JIT_RAX,
                                 (int32_t)offsetof(SjitExec, ret) +
                                 (int32_t)offsetof(BloomValue, type), JIT_RCX);
                if (is_box_type(t)) {
                    cg_copy_box_to_ex(&g, in->a, JIT_RAX);
                } else {
                    /* payload is at offset 8 inside BloomValue (s/i/f share it) */
                    load_v(&g, in->a, JIT_RCX);
                    sjit_asm_store(&as, JIT_RAX, -1, 0,
                                   (int32_t)offsetof(SjitExec, ret) + 8, JIT_RCX);
                }
                sjit_asm_jmp(&as, ep_ok);
                break;
            }
            case IR_RET_NONE:
                load_ex(&g, JIT_RAX);
                sjit_asm_mov_imm32(&as, JIT_RCX, (uint32_t)VAL_NONE);
                sjit_asm_store32(&as, JIT_RAX,
                                 (int32_t)offsetof(SjitExec, ret) +
                                 (int32_t)offsetof(BloomValue, type), JIT_RCX);
                sjit_asm_jmp(&as, ep_ok);
                break;
            case IR_LABEL:
                sjit_asm_bind(&as, g.label_base + in->label);
                break;
            case IR_JMP:
                sjit_asm_jmp(&as, g.label_base + in->label);
                break;
            case IR_JZ:
                load_v(&g, in->a, JIT_RAX);
                sjit_asm_test_rr(&as, JIT_RAX, JIT_RAX);
                sjit_asm_jcc(&as, JIT_CC_E, g.label_base + in->label);
                break;
            default:
                sjit_asm_free(&as);
                return 0;
        }
        if (as.overflow) { sjit_asm_free(&as); return 0; }
    }

    /* ── Epilogues ── */
    sjit_asm_bind(&as, ep_ok);
    sjit_asm_mov_imm32(&as, JIT_RAX, 0);
    sjit_asm_store(&as, JIT_RBP, -1, 0, g.status_off, JIT_RAX);
    sjit_asm_jmp(&as, ep_common);
    sjit_asm_bind(&as, ep_err);
    sjit_asm_mov_imm32(&as, JIT_RAX, 1);
    sjit_asm_store(&as, JIT_RBP, -1, 0, g.status_off, JIT_RAX);
    /* Native error: release every temporary that is still owned (operands of
       earlier sub-expressions, partial results).  Released/transferred temps
       were zeroed, so this is idempotent.  Locals are released below. */
    for (int v = 0; v < c->vcount; v++) {
        VReg *vr = &c->vregs[v];
        if (vr->is_local || vr->is_const) continue;
        if (vr->type == VAL_STR) {
            int skip = sjit_asm_label(&as);
            load_v(&g, v, JIT_RDI);
            sjit_asm_test_rr(&as, JIT_RDI, JIT_RDI);
            sjit_asm_jcc(&as, JIT_CC_E, skip);
            sjit_asm_call_abs(&as, (void *)bx_str_release);
            zero_v(&g, v);
            sjit_asm_bind(&as, skip);
        } else if (is_box_type(vr->type)) {
            lea_box(&g, v, JIT_RDI);
            sjit_asm_call_abs(&as, (void *)sjit_rt_drop_val);
            clear_box(&g, v);
        }
    }
    sjit_asm_bind(&as, ep_common);
    /* Stage 5c: export every capture the compiled body may have written back
       into the runtime-owned snapshot (ex->caps[k]); the runtime then moves
       it into the env slot.  Runs on the normal and the error path, before
       the capture cells are released below. */
    if (c->cap_count > 0) {
        int bsz = (int)sizeof(BloomValue);
        for (int k = 0; k < c->cap_count; k++) {
            if (!c->caps[k].written) continue;
            int lv = c->caps[k].local;
            uint8_t ct = c->caps[k].type;
            load_ex(&g, JIT_RAX);
            sjit_asm_load(&as, JIT_RDI, JIT_RAX, -1, 0,
                          (int)offsetof(SjitExec, caps));
            if (k > 0) {
                sjit_asm_mov_imm32(&as, JIT_RCX, (uint32_t)(k * bsz));
                sjit_asm_add_rr(&as, JIT_RDI, JIT_RCX);
            }
            if (is_box_type(ct)) {
                lea_box(&g, lv, JIT_RSI);
                sjit_asm_call_abs(&as, (void *)sjit_rt_cap_export_box);
            } else {
                load_v(&g, lv, JIT_RSI);
                sjit_asm_mov_imm32(&as, JIT_RDX, (uint32_t)ct);
                sjit_asm_call_abs(&as, (void *)sjit_rt_cap_export_scalar);
            }
        }
    }
    for (int li = 0; li < c->nlocals; li++) {
        int lv = c->locals[li];
        VReg *vr = &c->vregs[lv];
        if (vr->type == VAL_STR) {
            load_v(&g, lv, JIT_RDI);
            sjit_asm_call_abs(&as, (void *)bx_str_release);
        } else if (is_box_type(vr->type)) {
            lea_box(&g, lv, JIT_RDI);
            sjit_asm_call_abs(&as, (void *)sjit_rt_drop_val);
        }
    }
    sjit_asm_load(&as, JIT_RAX, JIT_RBP, -1, 0, g.status_off);
    /* rsp is still at the bottom of the frame here; the pushes above saved
       rbx, r12-r15 at [rbp-8 .. rbp-40].  Point rsp back at them before
       popping (leave only resets rsp after the pops). */
    sjit_asm_lea(&as, JIT_RSP, JIT_RBP, -40);
    sjit_asm_pop(&as, JIT_R15);
    sjit_asm_pop(&as, JIT_R14);
    sjit_asm_pop(&as, JIT_R13);
    sjit_asm_pop(&as, JIT_R12);
    sjit_asm_pop(&as, JIT_RBX);
    sjit_asm_leave(&as);
    sjit_asm_ret(&as);

    if (as.overflow) { sjit_asm_free(&as); return 0; }

    JitBuf *buf = jitbuf_new(as.len + 64);
    if (!buf) { sjit_asm_free(&as); return 0; }
    if (!jitbuf_append(buf, as.code, as.len)) {
        jitbuf_free(buf);
        sjit_asm_free(&as);
        return 0;
    }
    void *entry = jitbuf_finalize(buf);
    sjit_asm_free(&as);
    if (!entry) { jitbuf_free(buf); return 0; }

    /* U1b: build the slot descriptor for abort cleanup.  Every owned cell
       of the frame that can hold a heap reference (boxes, owned strings) is
       listed, plus scalar capture cells so their last value can be exported.
       Offsets were fixed by the frame layout above. */
    SjitSlot *ds = NULL;
    if (ns_owned > 0) {
        ds = (SjitSlot *)malloc((size_t)ns_owned * sizeof(SjitSlot));
        if (!ds) { jitbuf_free(buf); return 0; }
        int si = 0;
        for (int v = 0; v < c->vcount; v++) {
            const VReg *vr = &c->vregs[v];
            if (vr->is_const) continue;
            uint8_t kind;
            if (vr->loc == LOC_BOX) kind = SJIT_SLOT_BOX;
            else if (vr->type == VAL_STR) kind = SJIT_SLOT_STR;
            else if (vr->is_cap) kind = SJIT_SLOT_SCALAR;
            else continue;
            ds[si].off = vr->off;
            ds[si].cap = (int16_t)(vr->is_cap ? vr->cap_idx : -1);
            ds[si].kind = kind;
            ds[si].type = vr->type;
            si++;
        }
        out->slot_count = si;
        out->slots = ds;
    }

    out->code = entry;
    out->buf = buf;
    return 1;
}

/* ── Entry point: compile one signature ───────────────────────────────────── */

uint64_t sjit_value_type_bits(ValueType t) {
    return (uint64_t)(((unsigned)t) & 0xF);
}

uint64_t sjit_sig_of(const uint8_t *atypes, int pcount) {
    uint64_t s = (uint64_t)pcount;
    for (int i = 0; i < pcount; i++)
        s |= ((uint64_t)(atypes[i] & 0xF)) << (4 + 4 * i);
    return s;
}

int sjit_compile_spec(struct SjitSite *site, const uint8_t *atypes, int pcount,
                      const BloomValue *obs_args, Env *lookup_env,
                      SjitSpec *out) {
    if (!site || !site->ast || site->ast->type != NODE_FUNC) return 0;
    if (pcount != site->pcount || pcount > SJIT_MAX_PARAMS) return 0;

    Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
    if (!c) return 0;
    c->lookup_env = lookup_env;
    c->root_fn = site->ast;
    for (int i = 0; i < SJIT_MAX_PARAMS; i++) c->param_local[i] = -1;

    /* Parameters: scalar/list/map parameters get local vregs in declaration
       order (IR_PARAM loads them from ex->args in the prologue).  A Stage 5b
       VAL_FUNC parameter gets no value local: its observed function identity
       is recorded instead and a call to its name inlines that body. */
    for (int i = 0; i < pcount; i++) {
        uint8_t t = atypes[i];
        const char *pname = site->ast->param_names ? site->ast->param_names[i] : NULL;
        if (t == VAL_FUNC) {
            if (!obs_args || obs_args[i].type != VAL_FUNC ||
                !obs_args[i].func.body || !obs_args[i].func.chunk ||
                obs_args[i].func.pcount < 0 ||
                obs_args[i].func.pcount > SJIT_MAX_PARAMS) {
                free(c); return 0;
            }
            if (!pname || !pname[0]) { free(c); return 0; }
            c->fn_params[i].name = str_intern(pname);
            c->fn_params[i].has = 1;
            c->fn_params[i].body = (const void *)obs_args[i].func.body;
            c->fn_params[i].chunk = (const void *)obs_args[i].func.chunk;
            c->fn_params[i].closure_env = (const void *)obs_args[i].func.closure_env;
            c->fn_params[i].pcount = obs_args[i].func.pcount;
            continue;
        }
        if (t != VAL_STR && t != VAL_INT && t != VAL_BOOL && t != VAL_FLOAT) {
            free(c); return 0;
        }
        int lv = add_vreg(c, t, 1, site->ast->param_names[i]);
        if (lv < 0) { free(c); return 0; }
        c->param_local[i] = lv;
        c->locals[c->nlocals++] = lv;
        emit(c, IR_PARAM, 0, 0, lv, 0, (uint64_t)i, site->ast->line, site->ast->col);
    }
    c->fn_param_count = pcount;
    /* Stage 5c: free names in the body (and in inlined callees, which switch
       cur_capenv to their own closure env) resolve as captures. */
    c->cur_capenv = -1;
    if (lookup_env) {
        c->cur_capenv = capenv_get(c, SJIT_CAPENV_SELF, 0, (const void *)lookup_env);
        if (c->cur_capenv < 0) { free(c); return 0; }
    }

    /* Body: children[0] is the function's block. */
    int terminated = 0;
    int ok = 0;
    if (site->ast->child_count >= 1 && site->ast->children[0]) {
        ok = comp_block(c, site->ast->children[0], 0, &terminated);
    }
    if (ok && !c->fail && !terminated)
        emit(c, IR_RET_NONE, 0, 0, 0, 0, 0, site->line, site->col);
    if (!ok || c->fail || c->icount == 0) {
        drop_ctx_templates(c);
        free(c);
        return 0;
    }

    /* Store the signature in the spec for the entry guard. */
    memset(out, 0, sizeof(*out));
    out->sig = sjit_sig_of(atypes, pcount);
    out->pcount = pcount;
    for (int i = 0; i < pcount; i++) out->atypes[i] = atypes[i];
    out->req_count = c->req_count;
    for (int i = 0; i < c->req_count; i++) out->reqs[i] = c->reqs[i];
    for (int i = 0; i < pcount; i++) {
        out->fpcount[i] = -1;
        if (atypes[i] != VAL_FUNC) continue;
        out->fbody[i] = c->fn_params[i].body;
        out->fchunk[i] = c->fn_params[i].chunk;
        out->fenv[i] = (const void *)obs_args[i].func.closure_env;
        out->fpcount[i] = c->fn_params[i].pcount;
    }
    out->capenv_count = c->capenv_count;
    for (int i = 0; i < c->capenv_count; i++) {
        out->capenvs[i].kind = c->capenvs[i].kind;
        out->capenvs[i].index = c->capenvs[i].index;
    }
    out->cap_count = c->cap_count;
    for (int i = 0; i < c->cap_count; i++) {
        out->caps[i].env = c->caps[i].env;
        out->caps[i].type = c->caps[i].type;
        out->caps[i].written = c->caps[i].written;
        out->caps[i].name = c->caps[i].name;
    }

    /* Move compile-time map templates into a stable heap array.  The
       generated code embeds pointers to its elements, so the array address
       must not change once cg_compile starts. */
    if (c->tmpl_count > 0) {
        out->templates = (BloomValue *)malloc((size_t)c->tmpl_count *
                                              sizeof(BloomValue));
        if (!out->templates) {
            drop_ctx_templates(c);
            free(c);
            return 0;
        }
        for (int i = 0; i < c->tmpl_count; i++) {
            out->templates[i] = c->tmpl[i];
            memset(&c->tmpl[i], 0, sizeof(c->tmpl[i]));
        }
        out->template_count = c->tmpl_count;
        c->tmpl_count = 0;
    }

    int compiled = cg_compile(c, out);
    free(c);
    if (!compiled) {
        if (out->templates) {
            for (int i = 0; i < out->template_count; i++)
                value_drop(&out->templates[i]);
            free(out->templates);
            out->templates = NULL;
            out->template_count = 0;
        }
        return 0;
    }
    return 1;
}

/* Stage 6b: compile one whole-loop specialization.  The loop is a tiny
   hidden function: no parameters, every binding it touches is a capture of
   the entry env (SELF), validated and snapshotted by run_spec() on entry
   and exported back on exit / break / error.  List/map captures carry an
   explicit container guard (element/value type, and exact key set for a
   tracked map) derived from the live values seen at compile time. */
int sjit_compile_loop_spec(struct SjitSite *site, Env *lookup_env,
                           SjitSpec *out) {
    if (!site || site->kind != SJIT_SITE_LOOP || !site->ast ||
        (site->ast->type != NODE_LOOP_WHILE &&
         site->ast->type != NODE_LOOP_TIMES &&
         site->ast->type != NODE_LOOP_EACH))
        return 0;
    if (!lookup_env) return 0;

    Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
    if (!c) return 0;
    c->lookup_env = lookup_env;
    c->root_fn = NULL;
    for (int i = 0; i < SJIT_MAX_PARAMS; i++) c->param_local[i] = -1;
    c->loop_break_label = -1;
    c->loop_continue_label = -1;

    c->cur_capenv = capenv_get(c, SJIT_CAPENV_SELF, 0, (const void *)lookup_env);
    if (c->cur_capenv < 0) { free(c); return 0; }

    int ok;
    if (site->ast->type == NODE_LOOP_WHILE) ok = comp_loop_while(c, site->ast);
    else if (site->ast->type == NODE_LOOP_TIMES) ok = comp_loop_times(c, site->ast);
    else ok = comp_loop_each(c, site->ast);
    if (ok && !c->fail)
        ok = emit(c, IR_RET_NONE, 0, 0, 0, 0, 0, site->line, site->col) >= 0;
    if (!ok || c->fail || c->icount == 0) {
        drop_ctx_templates(c);
        free(c);
        return 0;
    }

    memset(out, 0, sizeof(*out));
    out->sig = 0;
    out->pcount = 0;
    out->req_count = c->req_count;
    for (int i = 0; i < c->req_count; i++) out->reqs[i] = c->reqs[i];
    out->capenv_count = c->capenv_count;
    for (int i = 0; i < c->capenv_count; i++) {
        out->capenvs[i].kind = c->capenvs[i].kind;
        out->capenvs[i].index = c->capenvs[i].index;
    }
    out->cap_count = c->cap_count;
    for (int i = 0; i < c->cap_count; i++) {
        VReg *v = &c->vregs[c->caps[i].local];
        out->caps[i].env = c->caps[i].env;
        out->caps[i].type = c->caps[i].type;
        out->caps[i].written = c->caps[i].written;
        out->caps[i].name = c->caps[i].name;
        out->caps[i].guards_container = 0;
        out->caps[i].elem = ELEM_UNSET;
        out->caps[i].map_guard_keys = 0;
        out->caps[i].map_nkeys = 0;
        if (v->type == VAL_LIST || v->type == VAL_MAP) {
            out->caps[i].guards_container = 1;
            out->caps[i].elem = v->elem;
            /* Guard the entry (pre-body) key set captured at resolve time;
               keys the body itself adds are not required on entry. */
            if (v->type == VAL_MAP && c->caps[i].pre_tracked) {
                out->caps[i].map_guard_keys = 1;
                out->caps[i].map_nkeys = c->caps[i].pre_nkeys;
                for (int k = 0; k < c->caps[i].pre_nkeys && k < SJIT_MAX_KEYS; k++)
                    out->caps[i].map_keys[k] = c->caps[i].pre_keys[k];
            }
        }
    }

    if (c->tmpl_count > 0) {
        out->templates = (BloomValue *)malloc((size_t)c->tmpl_count *
                                              sizeof(BloomValue));
        if (!out->templates) {
            drop_ctx_templates(c);
            free(c);
            return 0;
        }
        for (int i = 0; i < c->tmpl_count; i++) {
            out->templates[i] = c->tmpl[i];
            memset(&c->tmpl[i], 0, sizeof(c->tmpl[i]));
        }
        out->template_count = c->tmpl_count;
        c->tmpl_count = 0;
    }

    int compiled = cg_compile(c, out);
    free(c);
    if (!compiled) {
        if (out->templates) {
            for (int i = 0; i < out->template_count; i++)
                value_drop(&out->templates[i]);
            free(out->templates);
            out->templates = NULL;
            out->template_count = 0;
        }
        return 0;
    }
    return 1;
}

/* Stage 6c: compile one top-level `if/elif/else` block as one native body.
   Same hidden-function shape as a loop site: no parameters, every binding is
   a guarded SELF capture, written bindings are exported on exit / error. */
int sjit_compile_block_spec(struct SjitSite *site, Env *lookup_env,
                            SjitSpec *out) {
    if (!site || site->kind != SJIT_SITE_TOPBLOCK || !site->ast ||
        site->ast->type != NODE_IF)
        return 0;
    if (!lookup_env) return 0;

    Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
    if (!c) return 0;
    c->lookup_env = lookup_env;
    c->root_fn = NULL;
    for (int i = 0; i < SJIT_MAX_PARAMS; i++) c->param_local[i] = -1;
    c->loop_break_label = -1;
    c->loop_continue_label = -1;
    c->block_mode = 1;

    c->cur_capenv = capenv_get(c, SJIT_CAPENV_SELF, 0, (const void *)lookup_env);
    if (c->cur_capenv < 0) { free(c); return 0; }

    int term = 0;
    int ok = comp_stmt(c, site->ast, 0, &term);
    if (ok && !c->fail && term) ok = 0;      /* return is rejected in blocks */
    /* Polish 4: a block runs once, so a captured tracked map may grow or
       even lose an entry key as long as later compiled reads are only for
       keys statically tracked as present.  The entry guard requires the
       pre-body key set, and the body's final map is exported normally. */
    if (ok && !c->fail)
        ok = emit(c, IR_RET_NONE, 0, 0, 0, 0, 0, site->line, site->col) >= 0;
    if (!ok || c->fail || c->icount == 0) {
        drop_ctx_templates(c);
        free(c);
        return 0;
    }

    memset(out, 0, sizeof(*out));
    out->sig = 0;
    out->pcount = 0;
    out->req_count = c->req_count;
    for (int i = 0; i < c->req_count; i++) out->reqs[i] = c->reqs[i];
    out->capenv_count = c->capenv_count;
    for (int i = 0; i < c->capenv_count; i++) {
        out->capenvs[i].kind = c->capenvs[i].kind;
        out->capenvs[i].index = c->capenvs[i].index;
    }
    out->cap_count = c->cap_count;
    for (int i = 0; i < c->cap_count; i++) {
        VReg *v = &c->vregs[c->caps[i].local];
        out->caps[i].env = c->caps[i].env;
        out->caps[i].type = c->caps[i].type;
        out->caps[i].written = c->caps[i].written;
        out->caps[i].name = c->caps[i].name;
        out->caps[i].guards_container = 0;
        out->caps[i].elem = ELEM_UNSET;
        out->caps[i].map_guard_keys = 0;
        out->caps[i].map_nkeys = 0;
        if (v->type == VAL_LIST || v->type == VAL_MAP) {
            out->caps[i].guards_container = 1;
            out->caps[i].elem = v->elem;
            /* Polish 4: guard the entry (pre-body) key set captured at
               resolve time; keys the body itself adds are not required on
               entry. */
            if (v->type == VAL_MAP && c->caps[i].pre_tracked) {
                out->caps[i].map_guard_keys = 1;
                out->caps[i].map_nkeys = c->caps[i].pre_nkeys;
                for (int k = 0; k < c->caps[i].pre_nkeys && k < SJIT_MAX_KEYS; k++)
                    out->caps[i].map_keys[k] = c->caps[i].pre_keys[k];
            }
        }
    }

    if (c->tmpl_count > 0) {
        out->templates = (BloomValue *)malloc((size_t)c->tmpl_count *
                                              sizeof(BloomValue));
        if (!out->templates) {
            drop_ctx_templates(c);
            free(c);
            return 0;
        }
        for (int i = 0; i < c->tmpl_count; i++) {
            out->templates[i] = c->tmpl[i];
            memset(&c->tmpl[i], 0, sizeof(c->tmpl[i]));
        }
        out->template_count = c->tmpl_count;
        c->tmpl_count = 0;
    }

    int compiled = cg_compile(c, out);
    free(c);
    if (!compiled) {
        if (out->templates) {
            for (int i = 0; i < out->template_count; i++)
                value_drop(&out->templates[i]);
            free(out->templates);
            out->templates = NULL;
            out->template_count = 0;
        }
        return 0;
    }
    return 1;
}
