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
#include "../vm.h"          /* Chunk (func_ast) for M2 call candidates */
#include "../ffi.h"         /* foreign function identity + native signature */
#include "../value.h"       /* str_intern for Gate 4 string literals */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Op tables ─────────────────────────────────────────────────────────────── */

enum { JCAT_ARITH = 0, JCAT_CMP, JCAT_UNARY, JCAT_CONV, JCAT_LOGIC };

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
    { "and",  JCAT_LOGIC, JOP_LOGIC, JLOG_AND },
    { "or",   JCAT_LOGIC, JOP_LOGIC, JLOG_OR },
    { "int",  JCAT_CONV,  JOP_CONV,  JCV_INT },
    { "float",JCAT_CONV,  JOP_CONV,  JCV_FLOAT },
    { "str",  JCAT_CONV,  JOP_CONV,  JCV_STR },
    /* A7: bool(x) — the VM's OP_TO_BOOL, value_truthy of the argument. */
    { "bool", JCAT_CONV,  JOP_CONV,  JCV_BOOL },
    /* Item 9a: namespaced numeric conversions compile to the same JOP_CONV
       (the VM maps num.int/num.float to OP_INT_CONV/OP_FLOAT_CONV). */
    { "num.int",   JCAT_CONV, JOP_CONV, JCV_INT },
    { "num.float", JCAT_CONV, JOP_CONV, JCV_FLOAT },
};

/* ── JIT loop-body batch, item 9a: numeric builtin names ────────────────────
   The VM's builtin tables map these names to OP_ABS / OP_FLOOR / OP_CEIL /
   OP_SQRT / OP_POW / OP_NUM_ROUND; anything not listed here (min/max are
   stdlib user functions, round() alone is not a builtin, num.log/exp/...)
   is left to the VM. */
static const struct {
    const char *name;
    uint8_t     subop;
    uint8_t     arity;
} kJitBuiltinNames[] = {
    { "abs",       JBI_ABS,   1 }, { "num.abs",   JBI_ABS,   1 },
    { "floor",     JBI_FLOOR, 1 }, { "num.floor", JBI_FLOOR, 1 },
    { "ceil",      JBI_CEIL,  1 }, { "num.ceil",  JBI_CEIL,  1 },
    { "sqrt",      JBI_SQRT,  1 }, { "num.sqrt",  JBI_SQRT,  1 },
    { "pow",       JBI_POW,   2 }, { "num.pow",   JBI_POW,   2 },
    { "num.round", JBI_ROUND, 1 },
    /* A7: float builtins with the sqrt/pow argument rules (num.log also
       raises the VM's error for x <= 0 through a dynamic cold block). */
    { "num.log",     JBI_LOG,     1 },
    { "num.exp",     JBI_EXP,     1 },
    { "num.sigmoid", JBI_SIGMOID, 1 },
    { "num.tanh",    JBI_TANH,    1 },
    { "num.relu",    JBI_RELU,    1 },
    /* A7: list len (the VM maps len(var) / list.len(var) to OP_LEN_VAR /
       OP_LEN; only a native list variable/parameter compiles here). */
    { "len",         JBI_LEN,     1 },
    { "list.len",    JBI_LEN,     1 },
    { "str.len",     JBI_LEN,     1 },
    /* Gate 4: ffi.errno() — no arguments, returns the int errno snapshot
       captured right after the most recent foreign call. */
    { "ffi.errno",   JBI_ERRNO,   0 },
    /* list.at(list_var, idx): same element load as lst[idx]; an out-of-range
       index deopts the loop so the VM returns none (and the VM's argument
       errors for a non-list / non-int index fall back untouched). */
    { "list.at",     JBI_LIST_AT, 2 },
    /* P3 S4: str.from(x) — the VM maps it to OP_STR_CONV (value_to_str).
       Compiled natively in loop and function sites for int/float/bool
       arguments only; the result is an owned refcounted string (NSTR). */
    { "str.from",    JBI_STR_FROM, 1 },
    /* P4: str.bytes(s) -> int byte length (BxStrHdr.len, like OP_STR_BYTES).
       Loop/function sites only, NSTR argument only. */
    { "str.bytes",   JBI_STR_BYTES, 1 },
};

static int builtin_name_lookup(const char *name, uint8_t *subop, uint8_t *arity) {
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(kJitBuiltinNames) / sizeof(kJitBuiltinNames[0]); i++) {
        if (strcmp(kJitBuiltinNames[i].name, name) == 0) {
            *subop = kJitBuiltinNames[i].subop;
            *arity = kJitBuiltinNames[i].arity;
            return 1;
        }
    }
    return 0;
}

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
    [JOP_BUILTIN]  = { 2, JOPF_EXPR,      "BUILTIN" },
    [JOP_CALL]     = { 0, JOPF_EXPR,      "CALL" },
    [JOP_LOGIC]    = { 2, JOPF_EXPR,      "LOGIC" },
    [JOP_ASSIGN]   = { 1, JOPF_STMT,      "ASSIGN" },
    [JOP_BLOCK]    = { 0, JOPF_STMT,      "BLOCK" },
    [JOP_IF]       = { 2, JOPF_STMT,      "IF" },
    [JOP_WHILE]    = { 2, JOPF_STMT,      "WHILE" },
    [JOP_TIMES]    = { 2, JOPF_STMT,      "TIMES" },
    [JOP_EACH]     = { 0, JOPF_STMT,      "EACH" },
    [JOP_EXPR]     = { 1, JOPF_STMT,      "EXPR" },
    [JOP_BREAK]    = { 0, JOPF_STMT,      "BREAK" },
    [JOP_CONTINUE] = { 0, JOPF_STMT,      "CONTINUE" },
    [JOP_LETX]     = { 1, JOPF_STMT,      "LETX" },
    [JOP_EXIT]     = { 1, JOPF_STMT,      "EXIT" },
    [JOP_RET]      = { 1, JOPF_STMT,      "RET" },
    [JOP_TRY]      = { 0, JOPF_STMT,      "TRY" },
    [JOP_LISTPUSH] = { 2, JOPF_STMT,      "LISTPUSH" },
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
        case JTV_CMP_BB:
        case JTV_CMP_NN:
        case JTV_CMP_NONE_CONST: return JIT_TY_BOOL;
        case JTV_ERR:    return JIT_TY_ERR;
        case JTV_STR:    return JIT_TY_STR;
        case JTV_NSTR:   return JIT_TY_NSTR;
        case JTV_NONE:   return JIT_TY_NONE;
        case JTV_HANDLE: return JIT_TY_HANDLE;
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
        case JIT_TY_NSTR:  return JTV_NSTR;
        case JIT_TY_NONE:  return JTV_NONE;
        case JIT_TY_HANDLE: return JTV_HANDLE;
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
    /* ── JIT loop-body batch, item 6: switch lowering ──
       Counter for hidden switch-subject temp locals (`\x01sw<N>` names that
       no source identifier can collide with). */
    int          switch_seq;
    /* ── JIT loop-body batch, item 8a: `cycle N` hidden counter ──
       Names `\x01ct<N>` for the per-loop trip counter (a native-only frame
       slot, like `letx` locals; no source identifier can collide with it). */
    int          loop_seq;
    /* ── JIT loop-body batch, item 9b: inlined function body ──
       1 while building the body of a pure user function that is being
       expanded into the loop site (`jit_site_inline_calls`).  In this mode
       every identifier must be an in-scope native local (the callee's
       parameters and body `letx`s) — a free identifier (global read, the
       function's own name for recursion) declines the call, nested user
       calls decline, and `break`/`continue`/`exit`/`switch` decline. */
    int          inline_mode;
    /* ── Item 9c (M1): function-body site ──
       1 while building a JIT_SITE_FUNC body.  Every identifier must be one
       of the function's parameters (declared first as frame-slot variables
       and bound in `bind`) or an in-scope `letx` local; any other name
       (global read, captured variable, the function's own name) declines
       the function so the VM runs it. */
    int          func_mode;
    /* ── Item 9c (M3): loops inside function bodies ──
       Nesting depth of loops currently being built.  `break`/`continue`
       are only accepted at depth > 0; the loop helpers increment it around
       the body build (the condition/count expressions stay outside). */
    int          loop_depth;
    /* ── A1: try / catch inside a loop or function body ──
       scope_depth counts builder_push_scope nesting.  try_depth counts
       try/catch statements currently being built (the VM refuses nesting
       deeper than JIT_TRY_MAX at run time: "too many nested try blocks",
       so a deeper try declines the site and the VM reports it).
       poison_depth is the scope depth of the direct try/catch block being
       built (0 outside one): a `letx` declared at exactly that depth lives
       in a block that the VM compiles without a scope push, so its binding
       leaks into the enclosing scope at compile time but only exists at run
       time when the block actually ran.  Such locals are flagged
       JIT_VAR_POISONED and their names are remembered in `poison` (with the
       enclosing scope depth); any reference to that name resolved outside
       the declaring block declines the whole site to the VM. */
    int          scope_depth;
    int          try_depth;
    int          try_loop_depth[JIT_TRY_MAX];  /* loop_depth at each try's entry */
    int          poison_depth;   /* current try/catch scope depth (0 = none) */
    int          poison_base;    /* real (non-try) scope depth of this try   */
    unsigned long long try_scope_bits;  /* bit d set: scope at depth d is a try/catch block (depth < 64) */
    struct { int name_off; int depth; } *poison;
    int          poison_count, poison_cap;
} JitBuilder;

/* A1: the VM compiles try/catch blocks with no scope push, so a `letx`
   declared directly in one leaks into the nearest real scope around the
   try/catch statement (not the try block itself, and not a try block nested
   in the enclosing if/loop body).  The real scope of a try is found by
   skipping the try/catch scopes on top of the builder's scope stack. */
#define JIT_TRY_SCOPE_MAX 63
static int builder_try_base(const JitBuilder *b) {
    int d = b->scope_depth;
    while (d > 0 && ((b->try_scope_bits >> d) & 1ULL)) d--;
    return d;
}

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
    /* Same raw bits -> same entry (the VM constant pool does the same with
       const_same; types travel in the op tags, not in the pool). */
    for (int i = 0; i < b->s->const_count; i++)
        if (b->s->consts[i] == bits) return i;
    if (b->s->const_count >= 0xFFFE) { b->failed = 1; return -1; }
    if (!grow((void **)&b->s->consts, &b->s->const_cap, b->s->const_count + 1,
              sizeof(uint64_t))) {
        b->failed = 1;
        return -1;
    }
    b->s->consts[b->s->const_count] = bits;
    return b->s->const_count++;
}

/* Gate 4: interned string literal pool.  Same text -> same entry; the
   returned pointer is immortal (str_intern), so a frame slot that holds a
   literal can be released safely (a no-op). */
static int site_add_str(JitBuilder *b, const char *str) {
    if (b->failed) return -1;
    if (!str) str = "";
    JitSite *s = b->s;
    for (int i = 0; i < s->str_count; i++)
        if (strcmp(s->strs[i], str) == 0) return i;
    if (s->str_count >= 0xFFFE) { b->failed = 1; return -1; }
    if (!grow((void **)&s->strs, &s->str_cap, s->str_count + 1, sizeof(char *))) {
        b->failed = 1;
        return -1;
    }
    const char *interned = str_intern(str);
    if (!interned) { b->failed = 1; return -1; }
    s->strs[s->str_count] = (char *)interned;
    return s->str_count++;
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

/* Item 9b: append a call record (name copied into the names pool, argument
   roots already appended to the kid array).  The inline body is resolved
   later, at the loop's first native entry. */
static int site_add_call(JitBuilder *b, const char *name, uint8_t argc,
                         uint16_t args_off) {
    if (b->failed) return -1;
    if (!name) name = "";
    JitSite *s = b->s;
    if (s->call_count >= 0xFFFE) { b->failed = 1; return -1; }
    size_t len = strlen(name) + 1;
    if (s->names_len + (int)len > 0xFFFF) { b->failed = 1; return -1; }
    if (!grow((void **)&s->names, &s->names_cap, s->names_len + (int)len, 1)) {
        b->failed = 1; return -1;
    }
    if (!grow((void **)&s->calls, &s->call_cap, s->call_count + 1,
              sizeof(JitCall))) {
        b->failed = 1; return -1;
    }
    int off = s->names_len;
    memcpy(s->names + off, name, len);
    s->names_len += (int)len;
    JitCall *c = &s->calls[s->call_count];
    memset(c, 0, sizeof(*c));
    c->name_off = (uint16_t)off;
    c->args_off = args_off;
    c->argc = argc;
    c->state = 0;
    return s->call_count++;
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
    if (!(flags & (JIT_VAR_LOCAL | JIT_VAR_CAPTURED)) && b->resolve) {
        if (b->resolve(b->resolve_ctx, name, &depth, &ordinal)) {
            if (depth >= JIT_VAR_NO_HINT || ordinal >= JIT_VAR_NO_HINT)
                depth = ordinal = JIT_VAR_NO_HINT;
        } else {
            depth = ordinal = JIT_VAR_NO_HINT;
        }
    }
    JitVar *v = &s->vars[s->var_count];
    v->name_off = (uint16_t)off;
    v->iname = bx_intern(name);
    {
        uint32_t vh = 2166136261u;
        for (const char *sp = name; *sp; sp++) {
            vh ^= (unsigned char)*sp;
            vh *= 16777619u;
        }
        v->name_hash = vh;
    }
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

/* Item 9c (M4): a free value name read inside a function body.  Reuse an
   existing captured entry with the same name, else append a JIT_VAR_CAPTURED
   variable (its value comes from the runner's capture snapshot, never from
   an argument slot). */
static int site_add_captured_var(JitBuilder *b, const char *name) {
    if (b->failed) return -1;
    if (!name) name = "";
    JitSite *s = b->s;
    for (int i = 0; i < s->var_count; i++)
        if ((s->vars[i].flags & JIT_VAR_CAPTURED) &&
            strcmp(s->names + s->vars[i].name_off, name) == 0)
            return i;
    return site_new_var(b, name, JIT_VAR_CAPTURED);
}

/* ── JIT loop-body batch, item 4: loop-body `letx` name scoping ── */

static int builder_push_scope(JitBuilder *b) {
    if (!grow((void **)&b->marks, &b->mark_cap, b->mark_count + 1, sizeof(int))) {
        b->failed = 1;
        return 0;
    }
    b->marks[b->mark_count++] = b->bind_count;
    b->scope_depth++;
    return 1;
}

static void builder_pop_scope(JitBuilder *b) {
    if (b->mark_count <= 0) return;
    b->bind_count = b->marks[--b->mark_count];
    if (b->scope_depth > 0) {
        if (b->scope_depth < 64) b->try_scope_bits &= ~(1ULL << b->scope_depth);
        b->scope_depth--;
    }
    /* A1: poisoned names stay active only while their enclosing scope is
       still open (entries were appended with nondecreasing depth). */
    while (b->poison_count > 0 &&
           b->poison[b->poison_count - 1].depth > b->scope_depth)
        b->poison_count--;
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
    /* A1: a local declared directly in a try or catch block (hidden
       control-name temps `\x01...` excepted) is poisoned: the VM compiles
       those blocks without a scope push, so the name leaks out but is only
       defined at run time if the declaration ran. */
    if (b->poison_depth > 0 && b->scope_depth == b->poison_depth &&
        name && name[0] != '\x01') {
        JitVar *v = &b->s->vars[vi];
        v->flags |= JIT_VAR_POISONED;
        if (!grow((void **)&b->poison, &b->poison_cap, b->poison_count + 1,
                  sizeof(*b->poison))) {
            b->failed = 1;
            return -1;
        }
        b->poison[b->poison_count].name_off = v->name_off;
        b->poison[b->poison_count].depth = b->poison_base;
        b->poison_count++;
    }
    return vi;
}

/* Variable reference inside a site: an in-scope loop-body local wins,
   otherwise it is a parameter variable (env slot). */
static int site_add_var(JitBuilder *b, const char *name) {
    if (b->failed) return -1;
    int lv = builder_find_local(b, name);
    if (lv >= 0) return lv;
    /* A1: a name declared by `letx` directly in a try/catch block and
       referenced from outside that block: the VM's binding only exists at
       run time if the declaration actually ran, which a native frame slot
       cannot express — decline the site to the VM. */
    for (int k = b->poison_count - 1; k >= 0; k--) {
        if (b->scope_depth < b->poison[k].depth) continue;
        if (strcmp(b->s->names + b->poison[k].name_off, name) == 0) return -1;
    }
    /* Item 9b: inside an inlined function body only the callee's own
       parameters and locals may be referenced; any other name is a free
       variable (global read, recursion through the function's own name),
       so the call declines and the VM runs the loop. */
    if (b->inline_mode) return -1;
    /* Item 9c (M4): a free value name in a function body is a captured
       scalar (module-level or closure variable); the type pass declines an
       assignment to it, and the runner resolves/guards it every call. */
    if (b->func_mode) return site_add_captured_var(b, name);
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

int jit_site_var_is_captured(const JitSite *s, int i) {
    if (!s || i < 0 || i >= s->var_count) return 0;
    return (s->vars[i].flags & JIT_VAR_CAPTURED) != 0;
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

        /* Gate 4: string and none literals are compiled inside a top-level
           loop site and inside a function-body site (where local `letx`
           slots own their strings and parameters are borrowed).  Inlined
           bodies decline and keep the VM fallback. */
        case NODE_STRING_LIT: {
            if ((b->s->kind != JIT_SITE_LOOP &&
                 b->s->kind != JIT_SITE_FUNC) || b->inline_mode) return -1;
            int si = site_add_str(b, n->str_val);
            if (si < 0) return -1;
            return site_add_op(b, JOP_LIT, JLIT_STR, (uint16_t)si, 0,
                               n->line, n->col);
        }
        case NODE_NONE_LIT:
            if ((b->s->kind != JIT_SITE_LOOP &&
                 b->s->kind != JIT_SITE_FUNC) || b->inline_mode) return -1;
            return site_add_op(b, JOP_LIT, JLIT_NONE, 0, 0, n->line, n->col);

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
            if (!opname_lookup(n->str_val, JCAT_LOGIC, &fam, &sub) &&
                !build_arith_or_cmp(b, n, 0, &fam, &sub) &&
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
            /* Item 9a: numeric builtin call (abs/floor/ceil/sqrt/pow/
               num.round and their num.* aliases).  A wrong argument count
               is a VM compile error, so the site declines and the VM
               reports it at the call's position.  Arguments are built in
               source order so an error in the first fires first. */
            uint8_t bsub = 0, barity = 0;
            if (builtin_name_lookup(n->str_val, &bsub, &barity)) {
                if (n->child_count != (int)barity) return -1;
                int a0 = 0, a1 = 0;
                if (barity >= 1) {
                    a0 = build_expr(b, n->children[0]);
                    if (a0 < 0) return -1;
                }
                if (barity == 2) {
                    a1 = build_expr(b, n->children[1]);
                    if (a1 < 0) return -1;
                }
                return site_add_op(b, JOP_BUILTIN, bsub, (uint16_t)a0,
                                   (uint16_t)a1, n->line, n->col);
            }
            if (opname_lookup(n->str_val, JCAT_CONV, &fam, &sub)) {
                if (n->child_count != 1) return -1;
                int c = build_expr(b, n->children[0]);
                if (c < 0) return -1;
                return site_add_op(b, fam, sub, (uint16_t)c, 0, n->line, n->col);
            }
            /* ── JIT loop-body batch, item 9b: pure user-function call ──
               Loop sites only (expression sites keep declining user calls).
               The callee's definition is not known yet when the loop is
               compiled — functions can be imported at run time (stdlib
               min/max) — so the call is recorded by name with its argument
               roots; the first native entry resolves the function value in
               the env and expands the body (jit_site_inline_calls).  A
               loop-body `letx` local that shadows the call name is invisible
               to the VM's name lookup (native-only), so such a call declines
               here and the VM resolves it.  Arguments are built left to
               right so an argument error fires first. */
            /* Item 9c (M2): function bodies record calls too.  The callee is
               resolved in the env at run time and called natively through the
               runner's callee table (state JIT_CALL_NATIVE), so recursion and
               nested calls are ordinary call records here.  A body local or
               parameter with the call's name shadows it in the VM (the local
               could hold any value), so such a call declines.  Inlined bodies
               (item 9b, loop sites only) still refuse nested calls. */
            if (b->inline_mode) return -1;           /* no nested inlining */
            if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC)
                return -1;
            if (!n->str_val || !n->str_val[0]) return -1;
            if (n->child_count < 0 || n->child_count > JIT_MAX_CALL_ARGS)
                return -1;
            if (builder_find_local(b, n->str_val) >= 0) return -1;
            if (b->s->kind == JIT_SITE_FUNC &&
                b->s->call_count >= JIT_MAX_CALL_SITES) return -1;
            uint16_t roots[JIT_MAX_CALL_ARGS];
            int argc = n->child_count;
            for (int k = 0; k < argc; k++) {
                int r = build_expr(b, n->children[k]);
                if (r < 0) return -1;
                roots[k] = (uint16_t)r;
            }
            int koff = site_add_kids(b, roots, argc);
            if (koff < 0) return -1;
            int ci = site_add_call(b, n->str_val, (uint8_t)argc,
                                   (uint16_t)koff);
            if (ci < 0) return -1;
            if (b->s->kind == JIT_SITE_FUNC) b->s->calls[ci].state = JIT_CALL_NATIVE;
            return site_add_op(b, JOP_CALL, 0, (uint16_t)ci, 0,
                               n->line, n->col);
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
            if (b->inline_mode) return -1;   /* item 9b: no lists in callees */
            if (b->s->kind == JIT_SITE_BLOCK) return -1; /* A2: no lists yet */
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
static int build_loop_stmt(JitBuilder *b, const ASTNode *n);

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
    if (b->inline_mode) return -1;   /* item 9b: exit() declines in a callee */
    /* A3 (B7): top-level if blocks share the loop frame ABI, so they get
       the same exit stub (status 3 -> runner calls exit(code), no writeback,
       not catchable). */
    if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC &&
        b->s->kind != JIT_SITE_BLOCK)
        return -1;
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
            if (b->inline_mode) return -1;   /* item 9b: no loop control */
            if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC)
                return -1;
            if (b->loop_depth <= 0) return -1;
            /* A1: a jump to a loop that encloses the try block skips the
               VM's OP_POP_TRY, leaking a try frame (observable once 16
               accumulate) — decline so the VM runs it unchanged. */
            if (b->try_depth > 0 &&
                b->loop_depth <= b->try_loop_depth[b->try_depth - 1])
                return -1;
            return site_add_op(b, JOP_BREAK, 0, 0, 0, n->line, n->col);

        case NODE_CONTINUE:
            if (b->inline_mode) return -1;
            if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC)
                return -1;
            if (b->loop_depth <= 0) return -1;
            if (b->try_depth > 0 &&
                b->loop_depth <= b->try_loop_depth[b->try_depth - 1])
                return -1;
            return site_add_op(b, JOP_CONTINUE, 0, 0, 0, n->line, n->col);

        /* ── JIT loop-body batch, item 5: exit in the native loop ──
           `</>` always exits with code 0; `exit(code)` is the builtin
           call form (0 or 1 argument). */
        case NODE_EXIT:
            if (b->inline_mode) return -1;
            if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC &&
                b->s->kind != JIT_SITE_BLOCK)
                return -1;
            return build_exit_stmt(b, n, NULL);

        /* ── JIT loop-body batch, item 9b: `<~ expr` inside an inlined body ──
           Becomes JOP_RET: evaluate the expression (its value flows in rax /
           xmm0 to the call's end label) and jump there.  Only legal while
           building a pure function body; a `return` can never appear in an
           ordinary loop body (the parser/compiler rejects it there). */
        case NODE_RETURN: {
            if (!b->inline_mode && b->s->kind != JIT_SITE_FUNC) return -1;
            if (n->child_count != 1) return -1;
            int e = build_expr(b, n->children[0]);
            if (e < 0) return -1;
            return site_add_op(b, JOP_RET, 0, (uint16_t)e, 0,
                               n->line, n->col);
        }

        case NODE_CALL: {
            if (n->str_val && strcmp(n->str_val, "exit") == 0) {
                if (b->inline_mode) return -1;
                if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC &&
                    b->s->kind != JIT_SITE_BLOCK)
                    return -1;
                if (n->child_count > 1) return -1;
                return build_exit_stmt(b, n, n->child_count == 1
                                             ? n->children[0] : NULL);
            }
            /* Phase 3: `list.push(list_var, value)` statement in a loop
               body.  Special form like the VM compiler (name is never
               shadowed); the target must be an outer variable (not a
               loop-body local) and the value any native scalar expression.
               Wrong arity / non-identifier target decline so the VM
               reports its exact compile/runtime error. */
            if (n->str_val && strcmp(n->str_val, "list.push") == 0) {
                if (b->inline_mode) return -1;
                if (b->s->kind != JIT_SITE_LOOP) return -1;
                if (n->child_count != 2) return -1;
                const ASTNode *tn = n->children[0];
                if (!tn || tn->type != NODE_IDENTIFIER || !tn->str_val)
                    return -1;
                int vi = site_add_var(b, tn->str_val);
                if (vi < 0) return -1;
                if (jit_site_var_is_local(b->s, vi)) return -1;
                int val = build_expr(b, n->children[1]);
                if (val < 0) return -1;
                return site_add_op(b, JOP_LISTPUSH, 0, (uint16_t)vi,
                                   (uint16_t)val, n->line, n->col);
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
            /* Item 9c (M1): function bodies have `letx` locals too.
               A2: top-level if branches are their own scope (the builder
               pushes a scope per branch), so branch locals are private. */
            if ((b->s->kind != JIT_SITE_LOOP &&
                 b->s->kind != JIT_SITE_FUNC &&
                 b->s->kind != JIT_SITE_BLOCK) || b->inline_mode) return -1;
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

        /* ── JIT loop-body batch, item 6: switch / case in the loop body ──
           Lowered entirely in the builder — no JOP_SWITCH op and no new
           codegen.  The subject is evaluated once into a hidden temp local
           (a native-only frame slot like an item-4 `letx`; its name starts
           with a control byte, so no source identifier can name it), then a
           single JOP_IF chain compares the temp against each case expression
           in source order using JCM_CASE (the VM's OP_CASE_EQ) with the case
           blocks and the optional else block as the branches:
             - cases are evaluated lazily, top to bottom, until the first
               match; the first match runs and jumps past the rest (no
               fallthrough), exactly like the VM's compile of NODE_SWITCH;
             - each case block and the else block is its own lexical scope
               (the VM emits PUSH_SCOPE/POP_SCOPE around each), while the
               subject and case expressions are built outside those scopes;
             - the subject error (if any) fires from the JOP_LETX initializer
               before the temp is stored; a case-expression error fires from
               its own cold block when that case is reached;
             - `break`/`continue`/`exit` inside a case use the existing loop
               targets, like the VM.
           The type pass declines the whole loop when the subject or a case
           is not a compilable numeric/bool value, so the VM handles strings,
           errors, type mismatches and bool-vs-numeric cases exactly. */
        case NODE_SWITCH: {
            /* Item 9c (M1): switch lowering works in function bodies too. */
            if ((b->s->kind != JIT_SITE_LOOP &&
                 b->s->kind != JIT_SITE_FUNC) || b->inline_mode) return -1;
            int nc = n->child_count;
            if (nc < 3) return -1;
            const ASTNode *subj = n->children[0];
            int subject = build_expr(b, subj);
            if (subject < 0) return -1;
            char tmp[24];
            snprintf(tmp, sizeof(tmp), "\x01sw%d", b->switch_seq++);
            int tv = site_declare_local(b, tmp);
            if (tv < 0) return -1;
            int lx = site_add_op(b, JOP_LETX, 0, (uint16_t)tv,
                                 (uint16_t)subject, subj->line, subj->col);
            if (lx < 0) return -1;

            uint16_t roots[64];
            int count = 0;
            int i = 1;
            for (; i + 1 < nc; i += 2) {
                if (count + 2 > 62) return -1;
                int ce = build_expr(b, n->children[i]);
                if (ce < 0) return -1;
                int var = site_add_op(b, JOP_VAR, 0, (uint16_t)tv, 0,
                                      subj->line, subj->col);
                if (var < 0) return -1;
                int cmp = site_add_op(b, JOP_CMP, JCM_CASE, (uint16_t)var,
                                      (uint16_t)ce, n->children[i]->line,
                                      n->children[i]->col);
                if (cmp < 0) return -1;
                if (!builder_push_scope(b)) return -1;
                int blk = build_block(b, n->children[i + 1]);
                builder_pop_scope(b);
                if (blk < 0) return -1;
                roots[count++] = (uint16_t)cmp;
                roots[count++] = (uint16_t)blk;
            }
            if (i < nc) {
                if (count + 1 > 63) return -1;
                if (!builder_push_scope(b)) return -1;
                int blk = build_block(b, n->children[i]);
                builder_pop_scope(b);
                if (blk < 0) return -1;
                roots[count++] = (uint16_t)blk;
            }
            int koff = site_add_kids(b, roots, count);
            if (koff < 0) return -1;
            int ifop = site_add_op(b, JOP_IF, 0, (uint16_t)koff,
                                   (uint16_t)count, n->line, n->col);
            if (ifop < 0) return -1;
            /* The temp store and the compare/branch chain must both be
               reached by codegen, in that order: a two-statement block
               (the hidden temp binding is already in the enclosing builder
               scope, so this block adds no lexical scope of its own). */
            uint16_t wrap[2] = { (uint16_t)lx, (uint16_t)ifop };
            int wk = site_add_kids(b, wrap, 2);
            if (wk < 0) return -1;
            return site_add_op(b, JOP_BLOCK, 0, (uint16_t)wk, 2,
                               n->line, n->col);
        }

        /* ── A1: try / catch inside a loop or function body ──
           Becomes JOP_TRY with the try block root, the catch block root and
           a native local holding the caught message (a string; typed
           JIT_TY_STR by the type pass, so no numeric codegen can read it).
           Like the VM, the two blocks get no runtime scope of their own:
           the builder isolates their bindings lexically and poisons every
           name declared directly inside them (see JIT_VAR_POISONED), so a
           reference from outside the declaring block declines the site and
           the VM runs the loop.  The catch variable is a fresh local that
           only the landing pads write; nested try deeper than the VM's
           limit declines so the VM raises "too many nested try blocks". */
        case NODE_TRY_CATCH: {
            if (b->inline_mode) return -1;
            if (b->s->kind != JIT_SITE_LOOP && b->s->kind != JIT_SITE_FUNC)
                return -1;
            if (n->child_count != 2 || !n->str_val) return -1;
            if (b->try_depth >= JIT_TRY_MAX) return -1;
            const ASTNode *tb = n->children[0];
            const ASTNode *cb = n->children[1];
            if (!tb || tb->type != NODE_BLOCK || !cb || cb->type != NODE_BLOCK)
                return -1;

            if (b->scope_depth >= JIT_TRY_SCOPE_MAX) return -1;
            /* the real scope the VM leaks block declarations into */
            int base = builder_try_base(b);
            b->try_loop_depth[b->try_depth] = b->loop_depth;
            b->try_depth++;
            int saved_pd = b->poison_depth;
            int saved_pb = b->poison_base;
            if (!builder_push_scope(b)) { b->try_depth--; return -1; }
            b->try_scope_bits |= 1ULL << b->scope_depth;
            b->poison_depth = b->scope_depth;
            b->poison_base = base;
            int troot = build_block(b, tb);
            b->poison_depth = saved_pd;
            b->poison_base = saved_pb;
            builder_pop_scope(b);
            if (troot < 0) { b->try_depth--; return -1; }

            if (!builder_push_scope(b)) { b->try_depth--; return -1; }
            b->try_scope_bits |= 1ULL << b->scope_depth;
            b->poison_depth = b->scope_depth;
            b->poison_base = base;
            int cvar = site_declare_local(b, n->str_val);
            int croot = cvar >= 0 ? build_block(b, cb) : -1;
            b->poison_depth = saved_pd;
            b->poison_base = saved_pb;
            builder_pop_scope(b);
            b->try_depth--;
            if (croot < 0) return -1;

            uint16_t kd[2] = { (uint16_t)troot, (uint16_t)croot };
            int koff = site_add_kids(b, kd, 2);
            if (koff < 0) return -1;
            return site_add_op(b, JOP_TRY, 0, (uint16_t)koff, (uint16_t)cvar,
                               n->line, n->col);
        }

        /* ── Item 9c (M3): loops inside function bodies ──
           The root loop of a JIT_SITE_LOOP site is still built directly by
           jit_site_build; nested loops in a function body use the same
           builder helper (while / cycle N / cycle each).  Inlined loop-body
           callees (item 9b) keep declining loops. */
        case NODE_LOOP_WHILE:
        case NODE_LOOP_TIMES:
        case NODE_LOOP_EACH:
            /* Phase 3: loop sites may nest loops too (the outer loop body
               of a function's row loop contains the inner pixel loop).  The
               type pass and loop_gen_loop already support while / cycle N
               in both kinds; inlined callees still refuse loops. */
            if (b->inline_mode ||
                (b->s->kind != JIT_SITE_FUNC &&
                 b->s->kind != JIT_SITE_LOOP)) return -1;
            return build_loop_stmt(b, n);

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

/* ── Item 9c (M3): one loop statement (while / cycle N / cycle each) ──
   Shared by the root loop of a JIT_SITE_LOOP site and loops nested inside
   a function body (JIT_SITE_FUNC).  Builds the loop's condition or count
   at the current nesting depth, then the body one loop level deeper (so
   `break`/`continue` are accepted only inside a body), one lexical scope
   per iteration.  Returns the root op index, or -1 on decline/failure. */
static int build_loop_stmt(JitBuilder *b, const ASTNode *node) {
    if (!node) return -1;
    int root = -1;
    if (node->type == NODE_LOOP_WHILE && node->child_count == 2) {
        int cond = build_expr(b, node->children[0]);
        if (cond >= 0) {
            /* Item 4: the loop body is one lexical scope per iteration
               (the VM pushes a scope around the body), so a `letx` in the
               body is not visible in the condition. */
            if (!builder_push_scope(b)) return -1;
            b->loop_depth++;
            int body = build_block(b, node->children[1]);
            b->loop_depth--;
            builder_pop_scope(b);
            if (body >= 0)
                root = site_add_op(b, JOP_WHILE, 0, (uint16_t)cond,
                                   (uint16_t)body, node->line, node->col);
        }
    } else if (node->type == NODE_LOOP_TIMES && node->child_count == 2) {
        /* ── JIT loop-body batch, item 8a: `cycle N` ──
           The VM evaluates the count once into a hidden env variable
           `\x01c<d>`, then loops while `counter > 0`, decrementing it
           by int 1 before the back edge (`continue` jumps to the
           decrement).  The native loop is the same shape: the count
           expression is stored once into a hidden native-only counter
           slot (type int or float, from the count expression's type),
           the condition tests `counter > 0` directly in codegen, and
           the body's `continue` targets the decrement.  A non-numeric
           count (bool/string) or an erroring count expression declines
           the loop in the type pass, so the VM raises the exact error
           at the `cycle` line/column. */
        int cnt = build_expr(b, node->children[0]);
        int cv = -1;
        if (cnt >= 0) {
            char tmp[24];
            snprintf(tmp, sizeof(tmp), "\x01ct%d", b->loop_seq++);
            cv = site_declare_local(b, tmp);
        }
        int body = -1;
        if (cv >= 0 && builder_push_scope(b)) {
            b->loop_depth++;
            body = build_block(b, node->children[1]);
            b->loop_depth--;
            builder_pop_scope(b);
        }
        if (cv >= 0 && body >= 0) {
            uint16_t k[2] = { (uint16_t)cnt, (uint16_t)body };
            int koff = site_add_kids(b, k, 2);
            if (koff >= 0)
                root = site_add_op(b, JOP_TIMES, 0, (uint16_t)cv,
                                   (uint16_t)koff, node->line, node->col);
        }
    } else if (node->type == NODE_LOOP_EACH && node->child_count == 2) {
        /* ── JIT loop-body batch, item 8b: `cycle each` over a list ──
           VM semantics this mirrors (NODE_LOOP_EACH in vm.c): the
           iterable is evaluated once, a hidden int index starts at 0,
           and the loop runs while `index < len(iterable)`.  Each
           iteration has its own scope in which the loop variables are
           defined: with one variable it is the element
           (`iter[index]`); with two (`each a, b in xs`) a is the index
           and b is the element — a fresh binding per iteration, so the
           body may assign to it without touching the hidden counter.
           Only an identifier iterable (the list parameter) is accepted
           here; the type pass requires it to be a list parameter with
           one uniform int or float element type (item 3's rule), so
           maps, strings, expressions and non-list variables decline
           and the VM runs the loop (or raises its exact error).  A
           function body has no list parameters yet (item 9c M4), so
           `each` inside a function declines. */
        const ASTNode *itx = node->children[0];
        /* Only a loop-body `letx` local (JIT_VAR_LOCAL) shadows the iterable
           name; a function parameter is in `bind` too (item 9c M4) but is
           still the list parameter the loop iterates. */
        int itlv = (itx && itx->type == NODE_IDENTIFIER) ?
                   builder_find_local(b, itx->str_val) : -1;
        if (itx && itx->type == NODE_IDENTIFIER && node->str_val &&
            (itlv < 0 || !jit_site_var_is_local(b->s, itlv))) {
            int iter_vi = site_add_var(b, itx->str_val);
            if (iter_vi >= 0) {
                /* The op is added BEFORE the body so the type pass
                   (which walks ops in order) records the loop
                   variables' types before the body's JOP_VAR ops are
                   checked; its kid offset is filled in afterwards. */
                int op = site_add_op(b, JOP_EACH, 0, (uint16_t)iter_vi,
                                     0, node->line, node->col);
                int hidx = -1, vix = 0xFFFF, elem = -1, body = -1;
                if (op >= 0 && builder_push_scope(b)) {
                    char tmp[24];
                    snprintf(tmp, sizeof(tmp), "\x01ix%d", b->loop_seq++);
                    hidx = site_declare_local(b, tmp);
                    if (hidx >= 0 && node->index_var)
                        vix = site_declare_local(b, node->str_val);
                    if (hidx >= 0) {
                        if (node->index_var)
                            elem = (vix >= 0)
                                 ? site_declare_local(b, node->index_var)
                                 : -1;
                        else
                            elem = site_declare_local(b, node->str_val);
                    }
                    if (elem >= 0) {
                        b->loop_depth++;
                        body = build_block(b, node->children[1]);
                        b->loop_depth--;
                    }
                    builder_pop_scope(b);
                }
                if (op >= 0 && hidx >= 0 && elem >= 0 && body >= 0) {
                    uint16_t k[4] = { (uint16_t)body, (uint16_t)hidx,
                                      (uint16_t)vix, (uint16_t)elem };
                    int koff = site_add_kids(b, k, 4);
                    if (koff >= 0) {
                        b->s->ops[op].b = (uint16_t)koff;
                        root = op;
                    }
                }
            }
        }
    }
    return root;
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
        if (node->type == NODE_LOOP_WHILE || node->type == NODE_LOOP_TIMES ||
            node->type == NODE_LOOP_EACH)
            root = build_loop_stmt(&b, node);
    } else if (kind == JIT_SITE_BLOCK) {
        /* A2: one top-level if/elif/else statement.  build_stmt handles the
           NODE_IF branch scopes and declines anything outside the subset. */
        if (node->type == NODE_IF)
            root = build_stmt(&b, node);
    } else {
        root = build_expr(&b, node);
    }

    free(b.bind);
    free(b.marks);
    free(b.poison);
    if (b.failed || root < 0) {
        jit_site_free(b.s);
        return NULL;
    }
    b.s->root = (uint16_t)root;
    b.s->base_op_count = b.s->op_count;
    return b.s;
}

/* True when `node` always leaves the function through `<~`: a return
   statement, a block containing such a statement, or an if/elif/else or
   switch with an `else` whose every branch always returns.  A body whose last
   top-level statement satisfies this can never fall off the end returning
   none, so the function JIT can compile it just like one ending in `<~`. */
static int always_returns(const ASTNode *node) {
    if (!node) return 0;
    if (node->type == NODE_RETURN) return 1;
    if (node->type == NODE_BLOCK) {
        for (int i = 0; i < node->child_count; i++)
            if (always_returns(node->children[i])) return 1;
        return 0;
    }
    if (node->type == NODE_IF || node->type == NODE_SWITCH) {
        int nc = node->child_count;
        int first = (node->type == NODE_IF) ? 0 : 1;  /* switch: [subject, ...] */
        if (nc - first < 3) return 0;                 /* need a case/branch + else */
        if ((nc - first) % 2 == 0) return 0;          /* no else clause */
        for (int i = first; i < nc; i++) {
            if ((i - first) % 2 == 0) continue;       /* condition / case expr */
            if (!always_returns(node->children[i])) return 0;  /* branch block */
        }
        return 1;
    }
    return 0;
}

/* ── Item 9c (M1): function-body site ───────────────────────────────
   Built from the function's cloned definition AST (NODE_FUNC).  Parameters
   are declared first as frame-slot variables (not JIT_VAR_LOCAL: they map
   to the caller's argument vector, params[0..pcount-1]) and bound in the
   builder so only they and body `letx` locals are valid identifiers.  The
   body must be a block whose last top-level statement always returns — a
   `<~ expr`, or an if/elif/else or switch with an else whose every branch
   returns (always_returns); every return is JOP_RET and the type pass
   requires all of them to agree. */
JitSite *jit_site_build_func(const ASTNode *fn, JitResolveFn resolve,
                             void *ctx) {
    if (!fn || fn->type != NODE_FUNC || fn->child_count != 1) return NULL;
    const ASTNode *body = fn->children[0];
    if (!body || body->type != NODE_BLOCK) return NULL;
    if (body->child_count < 1) return NULL;
    if (!always_returns(body->children[body->child_count - 1]))
        return NULL;
    if (fn->param_count < 0 || fn->param_count > JIT_MAX_PARAMS) return NULL;
    if (fn->param_count > 0 && !fn->param_names) return NULL;

    JitBuilder b;
    memset(&b, 0, sizeof(b));
    b.resolve = resolve;
    b.resolve_ctx = ctx;
    b.func_mode = 1;
    b.s = (JitSite *)calloc(1, sizeof(JitSite));
    if (!b.s) return NULL;
    b.s->kind = JIT_SITE_FUNC;

    int ok = 1;
    if (!builder_push_scope(&b)) ok = 0;
    for (int i = 0; ok && i < fn->param_count; i++) {
        if (!fn->param_names[i]) { ok = 0; break; }
        /* Frame-slot parameter: not a JIT_VAR_LOCAL, index == parameter i. */
        int vi = site_new_var(&b, fn->param_names[i], 0);
        if (vi != i) { ok = 0; break; }
        if (!grow((void **)&b.bind, &b.bind_cap, b.bind_count + 1,
                  sizeof(int))) { b.failed = 1; ok = 0; break; }
        b.bind[b.bind_count++] = vi;
    }
    int root = -1;
    if (ok) root = build_block(&b, body);
    builder_pop_scope(&b);
    free(b.bind);
    free(b.marks);
    free(b.poison);
    if (!ok || b.failed || root < 0) {
        jit_site_free(b.s);
        return NULL;
    }
    b.s->root = (uint16_t)root;
    b.s->base_op_count = b.s->op_count;
    return b.s;
}

void jit_site_free(JitSite *s) {
    if (!s) return;
    /* Foreign call records retain their FfiFunc (foreign_call_candidate)
       so the pointer, symbol and name stay valid for the record's life. */
    for (int c = 0; c < s->call_count; c++)
        if (s->calls[c].ffi_ptr) ffi_func_release(s->calls[c].ffi_ptr);
    free(s->ops);
    free(s->kids);
    free(s->consts);
    free(s->strs);
    free(s->vars);
    free(s->names);
    free(s->calls);
    free(s);
}

/* ── JIT loop-body batch, item 9b: runtime call expansion ────────────────────
   Called once per loop site, at the first native entry, with the live env.
   Each call's name is resolved through the env chain; the bound value must
   be a VAL_FUNC whose attached AST copy (fn.func.body, kept with the
   function's chunk) is a closed, translatable body:
     - every parameter is supplied (argc == pcount, so defaults never run);
     - the body's last top-level statement is `<~ expr` (a fall-through
       `none` return is not representable in the numeric frame);
     - identifiers are the callee's parameters and body `letx` locals only
       (no global reads, no recursion through the function's own name), user
       calls inside the body are not inlined (no nested expansion), and
       break/continue/exit/switch/loops/list indexing decline.
   The body is built by the same builder as a loop body with `inline_mode`
   on; the parameters become fresh native locals (JIT_VAR_LOCAL), and the
   appended ops are the body's own post-order stream.  The callee's source
   positions come from the cloned AST, so runtime errors inside the body
   report the callee's line/column, exactly where the VM reports them.
   All-or-nothing per call: a failed build rolls the arrays back to their
   previous sizes and the loop stays in the VM. */
static void free_inline_builder(JitBuilder *b) {
    free(b->bind);
    free(b->marks);
    free(b->poison);
}

/* One call record: try to inline the callee's body (item 9b).  Returns 1
   and leaves the record in state JIT_CALL_INLINED when the body expanded;
   otherwise rolls the site arrays back, leaves state JIT_CALL_DECLINED and
   returns 0. */
static int inline_one_call(JitSite *s, JitCall *call, Env *env) {
    if (call->state == JIT_CALL_INLINED) return 1;
    call->state = JIT_CALL_DECLINED;
    const char *name = s->names + call->name_off;
    BloomValue *slot = env_get_ptr(env, name);
    if (!slot || slot->type != VAL_FUNC) return 0;
    const ASTNode *fn = slot->func.body;
    if (!fn || fn->type != NODE_FUNC || fn->child_count != 1) return 0;
    if (!slot->func.chunk || slot->func.pcount != (int)call->argc)
        return 0;
    if (fn->param_count != (int)call->argc) return 0;
    const ASTNode *body = fn->children[0];
    if (!body || body->type != NODE_BLOCK) return 0;
    if (body->child_count < 1 ||
        !always_returns(body->children[body->child_count - 1]))
        return 0;

    int op0 = s->op_count, kid0 = s->kid_count, const0 = s->const_count;
    int var0 = s->var_count, names0 = s->names_len;
    JitBuilder eb;
    memset(&eb, 0, sizeof(eb));
    eb.s = s;
    eb.inline_mode = 1;
    int ok = 1;
    for (int i = 0; i < call->argc; i++) {
        if (!fn->param_names || !fn->param_names[i]) { ok = 0; break; }
        int vi = site_declare_local(&eb, fn->param_names[i]);
        if (vi < 0) { ok = 0; break; }
        call->param_vars[i] = (uint16_t)vi;
    }
    int body_root = -1;
    if (ok && !eb.failed) body_root = build_block(&eb, body);
    if (eb.failed || body_root < 0) ok = 0;
    free_inline_builder(&eb);
    if (!ok) {
        s->op_count  = op0;
        s->kid_count = kid0;
        s->const_count = const0;
        s->var_count = var0;
        s->names_len = names0;
        return 0;
    }
    call->exp_start = (uint16_t)op0;
    call->exp_end   = (uint16_t)s->op_count;
    call->body_root = (uint16_t)body_root;
    call->fn_body   = (const void *)fn;
    call->fn_chunk  = (const void *)slot->func.chunk;
    call->state     = JIT_CALL_INLINED;
    return 1;
}

int jit_site_inline_calls(JitSite *s, Env *env) {
    if (!s) return 0;
    if (s->call_count == 0) return 1;
    if (!env) return 0;
    for (int c = 0; c < s->call_count; c++)
        if (!inline_one_call(s, &s->calls[c], env)) return 0;
    return 1;
}

/* Item 9c (M2): can call record `call` be a native call?  The name must
   resolve in the env to a bytecode function with exactly `argc` parameters
   (defaults are evaluated by the VM's prologue, so a shorter call declines
   and the VM produces the result / exact error).  The callee's own body is
   checked by the runner's call graph when it compiles the specialization. */
static int native_call_candidate(const JitSite *s, JitCall *call,
                                 Env *env) {
    const char *name = s->names + call->name_off;
    BloomValue *slot = env_get_ptr(env, name);
    if (!slot || slot->type != VAL_FUNC) return 0;
    if (!slot->func.chunk || !slot->func.chunk->func_ast) return 0;
    const ASTNode *fn = slot->func.body;
    if (!fn || fn->type != NODE_FUNC || fn->child_count != 1) return 0;
    if (slot->func.pcount != (int)call->argc) return 0;
    if (fn->param_count != (int)call->argc) return 0;
    /* identity for jit_site_calls_valid on later entries */
    call->fn_body  = (const void *)fn;
    call->fn_chunk = (const void *)slot->func.chunk;
    return 1;
}

/* Native JIT FFI: can call record `call` be a direct foreign call?  The name
   must resolve in the env to a bound foreign function (func.meta.foreign,
   chunk == NULL) whose signature is native-capable (no `str` argument or
   return, at most FFI_MAX_ARGS arguments) and whose declared arity equals
   the call's argument count.  The FfiFunc* identity, resolved symbol and
   frozen ABI types are copied into the record and the FfiFunc is retained
   for as long as the record lives (released in jit_site_free).  A runner's
   persistent site can outlive both the env binding and any compiled code
   (declined compile, LRU spec eviction, rebinding), so the record's
   ffi_ptr/ffi_sym/ffi_name must stay valid on its own; otherwise a freed
   FfiFunc's address could be reused and pass the ffi_ptr identity check
   against a stale symbol.  Every entry still re-verifies the binding
   against ffi_ptr.  Any mismatch leaves the record alone so the VM produces
   the exact result or error. */
static int foreign_call_candidate(const JitSite *s, JitCall *call,
                                  Env *env) {
    if (call->ffi_ptr) return 0;   /* record already owns a retained FfiFunc */
    if (call->argc > JIT_MAX_CALL_ARGS) return 0;
    const char *name = s->names + call->name_off;
    BloomValue *slot = env_get_ptr(env, name);
    if (!slot || !ffi_is_foreign(slot)) return 0;
    void *fp = ffi_foreign_ptr(slot);
    if (!fp) return 0;
    int fargc = 0;
    uint8_t atypes[JIT_MAX_CALL_ARGS];
    memset(atypes, 0, sizeof(atypes));
    uint8_t rtype = 0;
    void *sym = NULL;
    int allow_handles = (s->kind == JIT_SITE_LOOP);
    if (!ffi_native_signature(fp, allow_handles, &fargc, atypes, &rtype,
                              &sym)) return 0;
    if (fargc < 0 || fargc != (int)call->argc || !sym) return 0;
    ffi_func_retain(fp);
    call->ffi_ptr      = fp;
    call->ffi_sym      = sym;
    call->ffi_name     = ffi_func_name(fp);
    call->ffi_argc     = (uint8_t)fargc;
    call->ffi_ret_type = rtype;
    for (int i = 0; i < fargc; i++) call->ffi_arg_types[i] = atypes[i];
    call->fn_body  = NULL;
    call->fn_chunk = NULL;
    return 1;
}

int jit_site_prepare_foreign_calls(JitSite *s, Env *env) {
    if (!s) return 0;
    if (s->call_count == 0) return 1;
    if (!env) return 0;
    if (s->kind != JIT_SITE_FUNC) return 0;
    for (int c = 0; c < s->call_count; c++) {
        JitCall *call = &s->calls[c];
        if (call->state != JIT_CALL_NATIVE) continue;
        if (foreign_call_candidate(s, call, env))
            call->state = JIT_CALL_FOREIGN;
    }
    return 1;
}

int jit_site_prepare_calls(JitSite *s, Env *env) {
    if (!s) return 0;
    if (s->call_count == 0) return 1;
    if (!env) return 0;
    if (s->call_count > JIT_MAX_CALL_SITES) return 0;
    for (int c = 0; c < s->call_count; c++) {
        JitCall *call = &s->calls[c];
        if (call->state == JIT_CALL_INLINED ||
            call->state == JIT_CALL_NATIVE ||
            call->state == JIT_CALL_FOREIGN) continue;
        /* Item 9b inlining is tried first (unchanged); when the body is not
           translatable (nested calls, recursion, ...), a function value
           with a chunk and exact arity becomes a native call record. */
        if (inline_one_call(s, call, env)) continue;
        if (native_call_candidate(s, call, env)) {
            call->state = JIT_CALL_NATIVE;
            continue;
        }
        /* A bound foreign function with a native-capable signature and
           exact arity becomes a direct C call (copy-in/copy-out scalars).
           Anything else (str arguments, wrong arity, non-function) declines
           so the VM reports the exact result or error. */
        if (foreign_call_candidate(s, call, env)) {
            call->state = JIT_CALL_FOREIGN;
            continue;
        }
        call->state = JIT_CALL_DECLINED;
        return 0;
    }
    return 1;
}

/* A6: inline small leaf callees in a function-body site.  The builder marks
   every call record of a function site JIT_CALL_NATIVE; this pass tries the
   9b body expansion for each record and keeps it (JIT_CALL_INLINED) when
   the callee is a translatable leaf body and the appended ops stay within
   JIT_FUNC_INLINE_MAX_OPS.  A callee that cannot be inlined, or is too big,
   stays JIT_CALL_NATIVE and is compiled through the call graph exactly as
   before.  Nothing here can fail the site: an expansion that later fails
   the type pass is handled by the call-graph builder, which retries the
   node from a fresh all-native site. */
int jit_site_prepare_func_calls(JitSite *s, Env *env) {
    if (!s) return 0;
    if (s->call_count == 0) return 1;
    if (!env) return 0;
    if (s->kind != JIT_SITE_FUNC) return 0;
    for (int c = 0; c < s->call_count; c++) {
        JitCall *call = &s->calls[c];
        if (call->state != JIT_CALL_NATIVE) continue;
        int op0 = s->op_count, kid0 = s->kid_count, const0 = s->const_count;
        int var0 = s->var_count, names0 = s->names_len;
        const void *sb = call->fn_body, *sc = call->fn_chunk;
        if (inline_one_call(s, call, env) &&
            s->op_count - op0 <= JIT_FUNC_INLINE_MAX_OPS)
            continue;
        /* Not inlinable or too big: roll the expansion back (if any) and
           keep the native call record untouched. */
        s->op_count = op0;
        s->kid_count = kid0;
        s->const_count = const0;
        s->var_count = var0;
        s->names_len = names0;
        call->state = JIT_CALL_NATIVE;
        call->fn_body = sb;
        call->fn_chunk = sc;
        call->exp_start = call->exp_end = call->body_root = 0;
    }
    return 1;
}

int jit_site_calls_valid(const JitSite *s, Env *env) {
    if (!s || s->call_count == 0) return 1;
    if (!env) return 0;
    for (int c = 0; c < s->call_count; c++) {
        const JitCall *call = &s->calls[c];
        if (call->state == JIT_CALL_FOREIGN) {
            /* The name must still resolve to the very same bound foreign
               function (same FfiFunc*); a reassigned or shadowed callee
               makes this entry fall back to the VM. */
            BloomValue *slot = env_get_ptr(env, s->names + call->name_off);
            if (!slot || !ffi_is_foreign(slot)) return 0;
            if (ffi_foreign_ptr(slot) != call->ffi_ptr) return 0;
            continue;
        }
        if (call->state != JIT_CALL_INLINED && call->state != JIT_CALL_NATIVE)
            return 0;
        BloomValue *slot = env_get_ptr(env, s->names + call->name_off);
        if (!slot || slot->type != VAL_FUNC) return 0;
        if ((const void *)slot->func.body != call->fn_body ||
            (const void *)slot->func.chunk != call->fn_chunk) return 0;
    }
    return 1;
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
    /* Item 9c (M4): function-site params[] covers every frame slot (real
       parameters and captured variables at their variable indices). */
    if (s->kind == JIT_SITE_FUNC)
        return (vi >= 0 && vi < s->var_count) ? vi : -1;
    if (s->kind == JIT_SITE_LOOP || s->kind == JIT_SITE_BLOCK)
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
    if (s->kind == JIT_SITE_LOOP && params[pi].is_handle)
        return JIT_TY_HANDLE;              /* Gate 3a read-only handle param */
    if ((s->kind == JIT_SITE_LOOP || s->kind == JIT_SITE_FUNC) &&
        params[pi].is_str)
        return JIT_TY_NSTR;                      /* Gate 4 read-only str param */
    if (params[pi].is_bool) return JIT_TY_BOOL;  /* item 9c (M1) */
    if (params[pi].is_float) {
#if !BLOOMX_JIT_FLOAT
        return -1;
#else
        return JIT_TY_FLOAT;
#endif
    }
    return JIT_TY_INT;
}

/* Type one op (op index `i`) and fill tags[i].  Shared by the base op pass
   and the per-call inline body pass (item 9b): the body's ops are appended
   after the base ops, so a JOP_CALL types its expansion range with this same
   function when the base pass reaches the call.  `local_ty` is the type of
   every native local seen so far in this specialization (loop-body locals
   and, for an expanded call, the callee's parameter locals; body `letx`
   locals are recorded as the range is typed). */
/* A4 (item 7): a condition that is only tested for truthiness (`if`/`elif`,
   `not`) may be any value the native code can test like value_truthy():
   numeric/bool/error tags, a string local (the catch variable, a char* in
   its frame slot) or a list variable/parameter (truthy iff len > 0).  Every
   other consumer of those tags (arithmetic, comparisons, conversions,
   expression statements) still rejects them, so a string/list value can
   only travel from its producer into a condition or `not`. */
static int truthy_cond_ok(uint16_t tag) {
    if (jit_tag_type(tag) == JIT_TY_HANDLE) return 0;
    if (jit_tag_type(tag) >= 0) return 1;
    uint8_t v = jit_tag_variant(tag);
    return v == JTV_LIST_I || v == JTV_LIST_F;
}

/* String concat operand for a function body: a string literal or a
   variable (str parameter or native str local).  Both are borrowed pointers
   for the duration of the concat call, so the native code needs no owned
   temporary to keep them alive across the call.  Anything else (a nested
   concat, a str-returning foreign call) declines to the VM. */
static int concat_operand_borrowed(const JitSite *s, int opi) {
    if (opi < 0 || opi >= s->op_count) return 0;
    const JitOp *o = &s->ops[opi];
    if (o->family == JOP_VAR) return 1;
    return o->family == JOP_LIT && o->subop == JLIT_STR;
}

static int typecheck_one(const JitSite *s, int i, const JitMathParam *params,
                         int param_count, uint16_t *tags, int *local_ty,
                         JitCallResolveFn resolve, void *rctx) {
    {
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
                } else if (op->subop == JLIT_STR) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    if (op->a >= (uint16_t)s->str_count) return 0;
                    variant = JTV_NSTR;
                } else if (op->subop == JLIT_NONE) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    variant = JTV_NONE;
                } else return 0;
                break;

            case JOP_VAR: {
                /* Item 9c (M4): a list parameter used as a value carries a
                   JTV_LIST_I/F variant; every consumer except a native call
                   argument rejects it (jit_tag_type() is -1). */
                if (!jit_site_var_is_local(s, op->a)) {
                    int pi = var_param_slot(s, op->a, params, param_count);
                    if (pi >= 0 && params[pi].list_elem) {
                        if (params[pi].list_elem == 3) return 0; /* push-only */
                        if (params[pi].list_elem == 2) {
#if !BLOOMX_JIT_FLOAT
                            return 0;
#else
                            variant = JTV_LIST_F;
#endif
                        } else {
                            variant = JTV_LIST_I;
                        }
                        break;
                    }
                }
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
                if (rt != JIT_TY_INT && rt != JIT_TY_FLOAT && rt != JIT_TY_BOOL) {
                    /* Gate 4: local str/none bindings (loop and function). */
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    if (rt != JIT_TY_NSTR && rt != JIT_TY_NONE) return 0;
                }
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
                /* Item 9c (M3): exit inside a function body propagates as
                   status 3 to the runner, which calls exit(code).
                   A3 (B7): the same for a top-level if block. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC &&
                    s->kind != JIT_SITE_BLOCK)
                    return 0;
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
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                if (jit_site_var_is_local(s, op->a)) return 0;
                int pi = var_param_slot(s, op->a, params, param_count);
                if (pi < 0) return 0;
                int le = params[pi].list_elem;
                if (le != 1 && le != 2) return 0;
                int it = jit_tag_type(tags[op->b]);
                if (it < 0 || it == JIT_TY_STR || it == JIT_TY_NSTR ||
                    it == JIT_TY_NONE) return 0;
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
                if (op->subop == JUN_NOT && truthy_cond_ok(tags[op->a])) {
                    /* A4 (item 7): `not` of a string local or a list. */
                    variant = (ct == JIT_TY_ERR) ? JTV_ERR : JTV_BOOL;
                    break;
                }
                if (ct < 0 || ct == JIT_TY_STR || ct == JIT_TY_NSTR ||
                    ct == JIT_TY_NONE || ct == JIT_TY_HANDLE) return 0;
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
                /* A7: bool(x) — value_truthy of anything the native code
                   can test for truthiness (numeric, bool, catch-variable
                   string, list variable/parameter).  An erroring argument
                   keeps the ERR variant: its own error fires first. */
                if (op->subop == JCV_BOOL) {
                    if (!truthy_cond_ok(tags[op->a])) return 0;
                    variant = (jit_tag_type(tags[op->a]) == JIT_TY_ERR)
                                  ? JTV_ERR : JTV_BOOL;
                    break;
                }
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

            /* ── JIT loop-body batch, item 9a: numeric builtins ──
               Only int/float arguments are compiled.  A bool argument is a
               VM runtime error at the call's line/column, so the loop
               declines and the VM raises its exact message.  A string
               argument declines too (and string results stay out of the
               native loop).  Erroring arguments keep the ERR variant: the
               argument's own error fires first through gen_err.  sqrt and
               pow always produce a float (even for int arguments), floor,
               ceil and num.round produce an int through the VM's double
               conversion and cast, abs keeps the argument's type.  Under
               BLOOMX_JIT_FLOAT=0 only int abs is compiled, since every
               other builtin needs double intermediates. */
            case JOP_BUILTIN: {
                /* Item 9c (M1): numeric builtins also compile in function bodies.
                   A2: and in top-level if blocks. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC &&
                    s->kind != JIT_SITE_BLOCK) return 0;
                /* A7: len(xs) of a native list variable (loop sites) or list
                   parameter (function sites) -> int.  The operand must be a
                   real (non-local) variable; every other argument (number,
                   string, inlined-callee local) declines so the VM runs or
                   raises its exact "len() requires list or str". */
                if (op->subop == JBI_LEN) {
                    /* Gate 4: len(str) in loop and function sites counts
                       UTF-8 code points (bx_str_chars); len(none) raises
                       the VM's "len() requires list or str" through gen_err. */
                    if (s->kind == JIT_SITE_LOOP ||
                        s->kind == JIT_SITE_FUNC) {
                        int at = jit_tag_type(tags[op->a]);
                        if (at == JIT_TY_NSTR) { variant = JTV_I64; break; }
                        if (at == JIT_TY_NONE) { variant = JTV_ERR; break; }
                    }
                    const JitOp *aop = &s->ops[op->a];
                    if (aop->family != JOP_VAR) return 0;
                    if (jit_site_var_is_local(s, aop->a)) return 0;
                    uint8_t av = jit_tag_variant(tags[op->a]);
                    if (av != JTV_LIST_I && av != JTV_LIST_F) return 0;
                    int api = var_param_slot(s, aop->a, params, param_count);
                    if (api < 0 || api >= param_count ||
                        (params[api].list_elem != 1 &&
                         params[api].list_elem != 2)) return 0;
                    variant = JTV_I64;
                    break;
                }
                /* P4: str.bytes(s) -> int byte length.  Only a native
                   string (NSTR) argument in loop/function sites compiles;
                   an always-erroring none argument keeps the ERR variant so
                   the VM's "str.bytes() requires a string" fires through
                   gen_err.  Every other argument type declines so the VM
                   raises its exact message. */
                if (op->subop == JBI_STR_BYTES) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    int at = jit_tag_type(tags[op->a]);
                    if (at == JIT_TY_NSTR) { variant = JTV_I64; break; }
                    if (at == JIT_TY_NONE) { variant = JTV_ERR; break; }
                    return 0;
                }
                /* list.at(list_var, idx) -> int or float, the list's element
                   type.  Only a real (non-local) list variable/parameter
                   whose specialization proved a uniform int (list_elem 1) or
                   float (list_elem 2) element type compiles, and the index
                   must be an int-typed expression.  Everything else declines
                   so the VM runs or raises its exact argument error.  In the
                   native code an out-of-range index (where list.at returns
                   none) or an element type mismatch deopts the loop: the VM
                   then runs it from the top and produces the exact result. */
                if (op->subop == JBI_LIST_AT) {
                    if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_BLOCK)
                        return 0;
                    const JitOp *aop = &s->ops[op->a];
                    if (aop->family != JOP_VAR) return 0;
                    if (jit_site_var_is_local(s, aop->a)) return 0;
                    uint8_t av = jit_tag_variant(tags[op->a]);
                    if (av != JTV_LIST_I && av != JTV_LIST_F) return 0;
                    int api = var_param_slot(s, aop->a, params, param_count);
                    if (api < 0 || api >= param_count) return 0;
                    if (params[api].list_elem != (av == JTV_LIST_I ? 1 : 2))
                        return 0;
                    if (jit_tag_type(tags[op->b]) != JIT_TY_INT) return 0;
                    /* The OOB deopt IS reachable for list.at (an ordinary
                       result, not a broken guard), so the loop body must
                       not have already changed anything outside the native
                       frame when it happens: a deopt makes the VM rerun
                       the whole loop from the top.  A native list.push
                       (bx_jit_list_push mutates the heap list at once) or
                       any call record (native BloomX callees and foreign
                       calls can mutate lists) would then be applied twice.
                       Env-slot assignments stay in the native frame and are
                       discarded on deopt, so they are fine. */
                    if (s->call_count > 0) return 0;
                    for (int k = 0; k < s->op_count; k++)
                        if (s->ops[k].family == JOP_LISTPUSH) return 0;
#if !BLOOMX_JIT_FLOAT
                    if (av == JTV_LIST_F) return 0;
#endif
                    variant = (av == JTV_LIST_I) ? JTV_I64 : JTV_F64;
                    break;
                }
                /* P3 S4: str.from(x) in loop and function sites.  Only a
                   native int/float/bool argument compiles; the result is an
                   owned NSTR (same bytes as the VM's value_to_str).  A str,
                   none or handle argument, and any expr/block site, keep the
                   VM fallback.  An always-erroring argument keeps the ERR
                   variant so its own error fires first. */
                if (op->subop == JBI_STR_FROM) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    int at = jit_tag_type(tags[op->a]);
                    if (at < 0) return 0;
                    if (at == JIT_TY_ERR) { variant = JTV_ERR; break; }
                    if (at != JIT_TY_INT && at != JIT_TY_FLOAT &&
                        at != JIT_TY_BOOL) return 0;
#if !BLOOMX_JIT_FLOAT
                    if (at == JIT_TY_FLOAT) return 0;
#endif
                    variant = JTV_NSTR;
                    break;
                }
                /* Gate 4: ffi.errno() in loop and function sites. */
                if (op->subop == JBI_ERRNO) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    variant = JTV_I64;
                    break;
                }
                if (op->subop < JBI_ABS || op->subop > JBI_RELU) return 0;
                int na = (op->subop == JBI_POW) ? 2 : 1;
                int at0 = jit_tag_type(tags[op->a]);
                if (at0 < 0) return 0;
                int at1 = JIT_TY_INT;
                if (na == 2) {
                    at1 = jit_tag_type(tags[op->b]);
                    if (at1 < 0) return 0;
                }
                if (at0 == JIT_TY_STR || at1 == JIT_TY_STR) return 0;
                if (at0 == JIT_TY_HANDLE || at1 == JIT_TY_HANDLE) return 0;
                if (at0 == JIT_TY_ERR || at1 == JIT_TY_ERR) { variant = JTV_ERR; break; }
                if ((at0 != JIT_TY_INT && at0 != JIT_TY_FLOAT) ||
                    (na == 2 && at1 != JIT_TY_INT && at1 != JIT_TY_FLOAT))
                    return 0;
#if !BLOOMX_JIT_FLOAT
                if (op->subop != JBI_ABS || at0 == JIT_TY_FLOAT) return 0;
#endif
                if (op->subop == JBI_ABS)
                    variant = (at0 == JIT_TY_FLOAT) ? JTV_F64 : JTV_I64;
                else if (op->subop == JBI_FLOOR || op->subop == JBI_CEIL ||
                         op->subop == JBI_ROUND)
                    variant = JTV_I64;
                else
                    variant = JTV_F64;   /* sqrt, pow, log, exp, sigmoid, tanh, relu */
                break;
            }

            /* Polish 2: short-circuit `and`/`or`.  A native result must
               have one fixed type for the specialization, so both operands
               must be the same non-error int/float/bool type.  The result
               is the deciding operand (not a coerced bool), exactly like the
               VM; mixed, string/list or always-erroring operands decline to
               the VM.  gen_logic evaluates the right operand only when the
               left one does not decide the result. */
            case JOP_LOGIC: {
                if (op->subop != JLOG_AND && op->subop != JLOG_OR) return 0;
                int lt = jit_tag_type(tags[op->a]);
                int rt = jit_tag_type(tags[op->b]);
                if (lt < 0 || rt < 0) return 0;
                if (lt == JIT_TY_STR || rt == JIT_TY_STR ||
                    lt == JIT_TY_NSTR || rt == JIT_TY_NSTR ||
                    lt == JIT_TY_NONE || rt == JIT_TY_NONE ||
                    lt == JIT_TY_HANDLE || rt == JIT_TY_HANDLE) return 0;
                if (lt == JIT_TY_ERR || rt == JIT_TY_ERR) return 0;
                if (lt != rt) return 0;
                if (lt != JIT_TY_INT && lt != JIT_TY_FLOAT &&
                    lt != JIT_TY_BOOL) return 0;
#if !BLOOMX_JIT_FLOAT
                if (lt == JIT_TY_FLOAT) return 0;
#endif
                variant = variant_for_type(lt);
                break;
            }

            case JOP_ARITH: {
                int lt = jit_tag_type(tags[op->a]);
                int rt = jit_tag_type(tags[op->b]);
                if (lt < 0 || rt < 0) return 0;
                /* P3 widening: `str + str` in a function body.  Both
                   operands must be a plain string literal or a variable so
                   the native code borrows both pointers and only the result
                   is owned.  Runtime none (NULL) is checked in codegen and
                   raises the VM's "type mismatch in binary operation". */
                if (op->subop == JAR_ADD && lt == JIT_TY_NSTR &&
                    rt == JIT_TY_NSTR && s->kind == JIT_SITE_FUNC &&
                    concat_operand_borrowed(s, op->a) &&
                    concat_operand_borrowed(s, op->b)) {
                    variant = JTV_NSTR;
                    break;
                }
                if (lt == JIT_TY_STR || rt == JIT_TY_STR ||
                    lt == JIT_TY_NSTR || rt == JIT_TY_NSTR ||
                    lt == JIT_TY_NONE || rt == JIT_TY_NONE ||
                    lt == JIT_TY_HANDLE || rt == JIT_TY_HANDLE) return 0;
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
                if (lt == JIT_TY_HANDLE || rt == JIT_TY_HANDLE) return 0;
                if (lt == JIT_TY_ERR || rt == JIT_TY_ERR) { variant = JTV_ERR; break; }
                /* A native int/float is never none (the VM: `1 == none` is
                   false, `1 != none` is true), so `x == none` / `x != none`
                   with a numeric operand compiles to a constant once the
                   numeric side is evaluated (it may still deopt, e.g. a
                   list.at out of range).  This is what lets the usual
                   `letx v: list.at(xs, i)` / `if v != none: ...` loop stay
                   native.  Every other none combination keeps the rules
                   below. */
                if (lt == JIT_TY_NONE || rt == JIT_TY_NONE) {
                    int other = (lt == JIT_TY_NONE) ? rt : lt;
                    if ((other == JIT_TY_INT || other == JIT_TY_FLOAT) &&
                        (op->subop == JCM_EQ || op->subop == JCM_NE) &&
                        (s->kind == JIT_SITE_LOOP || s->kind == JIT_SITE_FUNC)) {
#if !BLOOMX_JIT_FLOAT
                        if (other == JIT_TY_FLOAT) return 0;
#endif
                        variant = JTV_CMP_NONE_CONST;
                        break;
                    }
                }
                /* Gate 4: == / != between str/none operands (loop sites):
                   the VM compares two strings by bytes and treats none as
                   distinct from every string (NULL pointer == none). */
                if (lt == JIT_TY_NSTR || lt == JIT_TY_NONE ||
                    rt == JIT_TY_NSTR || rt == JIT_TY_NONE) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    if ((lt != JIT_TY_NSTR && lt != JIT_TY_NONE) ||
                        (rt != JIT_TY_NSTR && rt != JIT_TY_NONE)) return 0;
                    if (op->subop != JCM_EQ && op->subop != JCM_NE) return 0;
                    variant = JTV_CMP_NN;
                    break;
                }
                if (lt == JIT_TY_STR || rt == JIT_TY_STR) return 0;
                if (lt == JIT_TY_BOOL || rt == JIT_TY_BOOL) {
                    if (lt == JIT_TY_BOOL && rt == JIT_TY_BOOL &&
                        (op->subop == JCM_EQ || op->subop == JCM_NE ||
                         op->subop == JCM_CASE))
                        variant = JTV_CMP_BB;
                    else if (op->subop == JCM_CASE || op->subop == JCM_EQ ||
                             op->subop == JCM_NE)
                        /* `==` / `!=` / `case` of a bool with a numeric is
                           "not equal" in the VM, never a type error —
                           decline so the VM runs the loop unchanged */
                        return 0;
                    else
                        variant = JTV_ERR;
                    break;
                }
                if (op->subop < JCM_EQ ||
                    (op->subop > JCM_GE && op->subop != JCM_CASE)) return 0;
                if (lt == JIT_TY_INT && rt == JIT_TY_INT)         variant = JTV_CMP_II;
                else if (lt == JIT_TY_FLOAT && rt == JIT_TY_FLOAT) variant = JTV_CMP_FF;
                else if (lt == JIT_TY_INT)                        variant = JTV_CMP_IF;
                else                                              variant = JTV_CMP_FI;
                break;
            }

            case JOP_ASSIGN: {
                /* Item 4: a type-preserving assignment works for both a
                   parameter and a loop-body local (the local keeps its
                   initializer's type).  Item 9c (M4): captured variables are
                   read-only; an assignment declines to the VM. */
                if (jit_site_var_is_captured(s, op->a)) return 0;
                int vt = var_type(s, op->a, params, param_count, local_ty);
                if (vt < 0 || vt == JIT_TY_HANDLE) return 0;
                /* Gate 4 (Q2): assigning a str is compiled only for a
                   loop-local NSTR slot; an outer string parameter or a
                   non-local variable declines to the VM. */
                if (vt == JIT_TY_NSTR) {
                    if (s->kind != JIT_SITE_LOOP &&
                        s->kind != JIT_SITE_FUNC) return 0;
                    if (!jit_site_var_is_local(s, op->a)) return 0;
                    int srt = jit_tag_type(tags[op->b]);
                    if (srt != JIT_TY_NSTR) return 0;
                    variant = variant_for_type(vt);
                    break;
                }
                /* A1: a string local (a catch variable) is never assigned
                   in native code. */
                if (vt != JIT_TY_INT && vt != JIT_TY_FLOAT && vt != JIT_TY_BOOL)
                    return 0;
                int rt = jit_tag_type(tags[op->b]);
                if (rt < 0 || rt != vt) return 0;
                variant = variant_for_type(vt);
                break;
            }

            case JOP_EXPR: {
                int et = jit_tag_type(tags[op->a]);
                if (et < 0 || et == JIT_TY_STR || et == JIT_TY_HANDLE) return 0;
                if ((et == JIT_TY_NSTR || et == JIT_TY_NONE) &&
                    s->kind != JIT_SITE_LOOP &&
                    s->kind != JIT_SITE_FUNC) return 0;
                variant = variant_for_type(et);
                break;
            }

            case JOP_IF: {
                int n = op->b;
                int koff = op->a;
                if (koff < 0 || koff + n > s->kid_count || n < 2) return 0;
                for (int k = 0; k + 1 < n; k += 2) {
                    /* A4 (item 7): string locals and lists are tested for
                       truthiness in a condition (gen_truthy); numeric/bool
                       tags work as before.  A loop condition (`while`) still
                       declines for strings and lists. */
                    if (!truthy_cond_ok(tags[s->kids[koff + k]])) return 0;
                }
                break;
            }

            case JOP_WHILE: {
                /* Item 9c (M3): loops inside function bodies. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                int ct = jit_tag_type(tags[op->a]);
                if (ct < 0 || ct == JIT_TY_STR || ct == JIT_TY_HANDLE) return 0;
                if ((ct == JIT_TY_NSTR || ct == JIT_TY_NONE) &&
                    s->kind != JIT_SITE_LOOP &&
                    s->kind != JIT_SITE_FUNC) return 0;
                break;
            }

            /* ── JIT loop-body batch, item 8a: `cycle N` ──
               The hidden counter local takes the count expression's type.
               Only an int or float count is compiled: the VM's `counter > 0`
               test treats a bool or string count as a type error at the
               `cycle` line/column, so those (and erroring count expressions)
               decline and the VM raises its exact error.  A float count
               counts down by 1.0 (ceil(N) iterations for positive N, zero
               for NaN / 0 / negative), the same as the VM's hidden float
               counter. */
            case JOP_TIMES: {
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                int vi = op->a, koff = op->b;
                if (vi < 0 || vi >= s->var_count ||
                    !jit_site_var_is_local(s, vi))
                    return 0;
                if (local_ty[vi] != -1) return 0;
                if (koff < 0 || koff + 2 > s->kid_count) return 0;
                int ct = jit_tag_type(tags[s->kids[koff]]);
                if (ct != JIT_TY_INT && ct != JIT_TY_FLOAT) return 0;
#if !BLOOMX_JIT_FLOAT
                if (ct == JIT_TY_FLOAT) return 0;
#endif
                local_ty[vi] = ct;
                variant = variant_for_type(ct);
                break;
            }

            /* ── JIT loop-body batch, item 8b: `cycle each` over a list ──
               The iterable variable must be a list parameter with one
               uniform element type (item 3's classification: 1 = int,
               2 = float).  Maps, strings, expressions and non-list values
               decline so the VM runs the loop or raises its exact error.
               The hidden index counter and the visible index variable (two
               variable form) are int; the element variable takes the list's
               element type.  A float list declines under
               -DBLOOMX_JIT_FLOAT=0.  The root op precedes the body in the
               op array, so these local types are known before any body op
               is checked. */
            case JOP_EACH: {
                /* Item 9c (M4): allowed in function sites too; the iterable
                   must be a list parameter (real parameter, never a local or
                   a captured scalar). */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                int vi = op->a, koff = op->b;
                if (koff < 0 || koff + 4 > s->kid_count) return 0;
                if (vi < 0 || vi >= s->var_count ||
                    jit_site_var_is_local(s, vi))
                    return 0;
                int pi = var_param_slot(s, vi, params, param_count);
                if (pi < 0) return 0;
                int le = params[pi].list_elem;
                if (le != 1 && le != 2) return 0;
#if !BLOOMX_JIT_FLOAT
                if (le == 2) return 0;
#endif
                int idxl = s->kids[koff + 1];
                int vixl = s->kids[koff + 2];
                int el   = s->kids[koff + 3];
                if (idxl >= s->var_count || !jit_site_var_is_local(s, idxl))
                    return 0;
                if (vixl != 0xFFFF &&
                    (vixl >= s->var_count || !jit_site_var_is_local(s, vixl)))
                    return 0;
                if (el >= s->var_count || !jit_site_var_is_local(s, el))
                    return 0;
                if (local_ty[idxl] != -1 || local_ty[el] != -1) return 0;
                if (vixl != 0xFFFF && local_ty[vixl] != -1) return 0;
                int et = (le == 2) ? JIT_TY_FLOAT : JIT_TY_INT;
                local_ty[idxl] = JIT_TY_INT;
                if (vixl != 0xFFFF) local_ty[vixl] = JIT_TY_INT;
                local_ty[el] = et;
                variant = variant_for_type(et);
                break;
            }

            case JOP_BLOCK:
                if (op->a + op->b > s->kid_count) return 0;
                break;

            case JOP_BREAK:
            case JOP_CONTINUE:
                /* Item 9c (M3): the builder only accepts break/continue
                   inside a loop body (loop_depth > 0), so in a function
                   site they always target an enclosing native loop. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                break;

            /* ── JIT loop-body batch, item 9b: `<~ expr` in an inlined body ──
               The returned value must be a native int, float or bool; a
               string or an always-erroring return expression declines the
               loop so the VM runs the call.  The op's variant is the
               returned type; JOP_CALL checks that every return in the body
               agrees. */
            case JOP_RET: {
                /* Item 9c (M1): top-level returns of a function body.
                   Gate 4: function bodies may also return str or none. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                int rt = jit_tag_type(tags[op->a]);
                if (rt != JIT_TY_INT && rt != JIT_TY_FLOAT &&
                    rt != JIT_TY_BOOL) {
                    if (s->kind != JIT_SITE_FUNC) return 0;
                    if (rt != JIT_TY_NSTR && rt != JIT_TY_NONE) return 0;
                }
                variant = variant_for_type(rt);
                break;
            }

            /* ── A1: try / catch statement ──
               Both blocks are ordinary statement blocks whose ops are already
               typed (post-order).  The catch variable is a native local
               pre-typed JIT_TY_STR above; any numeric use of it fails the
               other ops' checks and declines the site so the VM runs the
               exact behaviour (including `write(e)`).  The op's own tag
               stays empty: codegen dispatches on the family and never asks
               for the op's value type. */
            /* ── Phase 3: loop-body `list.push(list_var, value)` ──
               The list must be an outer variable classified list_elem 3
               (empty at loop entry, push-only): it is never read, indexed,
               tested or passed as a value in this specialization, so the
               only mutation is the append itself (COW handled by
               bx_list_grow).  The appended value is a native scalar (int,
               float or bool); an always-erroring value keeps the ERR
               variant so its own error fires before the push. */
            case JOP_LISTPUSH: {
                if (s->kind != JIT_SITE_LOOP) return 0;
                int vi = op->a;
                if (vi < 0 || vi >= s->var_count) return 0;
                if (jit_site_var_is_local(s, vi)) return 0;
                int pi = var_param_slot(s, vi, params, param_count);
                if (pi < 0 || pi >= param_count ||
                    params[pi].list_elem != 3) return 0;
                if (op->b < 0 || op->b >= s->op_count) return 0;
                int vt = jit_tag_type(tags[op->b]);
                if (vt == JIT_TY_ERR) { variant = JTV_ERR; break; }
#if !BLOOMX_JIT_FLOAT
                if (vt == JIT_TY_FLOAT) return 0;
#endif
                if (vt != JIT_TY_INT && vt != JIT_TY_FLOAT &&
                    vt != JIT_TY_BOOL) return 0;
                variant = variant_for_type(vt);
                break;
            }

            case JOP_TRY: {
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                int koff = op->a;
                if (koff < 0 || koff + 2 > s->kid_count) return 0;
                if (op->b >= s->var_count || !jit_site_var_is_local(s, op->b))
                    return 0;
                if (local_ty[op->b] != JIT_TY_STR) return 0;
                int tr = s->kids[koff], cr = s->kids[koff + 1];
                if (tr < 0 || tr >= s->op_count || cr < 0 || cr >= s->op_count)
                    return 0;
                break;
            }

            /* ── JIT loop-body batch, item 9b: pure user-function call ──
               Arguments must be int or float (bool/string/erroring arguments
               decline; the VM raises its exact error).  Each parameter local
               takes its argument's type for this specialization, then the
               call's appended body range is typed in order with the shared
               local-type table (the body's ops only reference the callee's
               own locals and earlier ops in the range).  Every JOP_RET in the
               body must return the same type — that is the call's result
               type.  Under BLOOMX_JIT_FLOAT=0 float arguments decline.
               Item 9c (M2): a JIT_CALL_NATIVE record (every call in a
               function body, or a loop call the inliner could not expand)
               is not inlined; the arguments are typed here (int, float or
               bool — the callee's specialization has one slot per parameter
               with that type) and the resolver returns the callee's return
               type, which becomes this op's type. */
            case JOP_CALL: {
                if (op->a >= (uint16_t)s->call_count) return 0;
                const JitCall *call = &s->calls[op->a];
                if (call->argc > JIT_MAX_CALL_ARGS) return 0;
                if ((int)call->args_off + (int)call->argc > s->kid_count)
                    return 0;
                /* Native JIT FFI: a direct foreign call.  Every argument
                   must be exactly the BloomX type the declared FFI type
                   requires (int32/int64 <- int, float32/float64 <- float,
                   bool <- bool; no bool/str/list coercion, matching
                   ffi_invoke's strict checks).  Any mismatch declines the
                   site so the VM runs the call and reports its exact result
                   or error.  The result type follows the declared return
                   type.  Float types decline when BLOOMX_JIT_FLOAT=0. */
                if (call->state == JIT_CALL_FOREIGN) {
                    if (s->kind != JIT_SITE_FUNC && s->kind != JIT_SITE_LOOP)
                        return 0;
                    if (!call->ffi_ptr || !call->ffi_sym) return 0;
                    if ((int)call->ffi_argc != (int)call->argc) return 0;
                    if (call->ffi_argc > JIT_MAX_CALL_ARGS) return 0;
                    /* Gate 4: str arguments and str/none returns compile in
                       loop sites and function-body sites (function-body
                       parity). */
                    for (int k = 0; k < call->argc; k++) {
                        int root = s->kids[call->args_off + k];
                        if (root >= i) return 0;
                        int at = jit_tag_type(tags[root]);
                        int want = call->ffi_arg_types[k];
                        int ok = 0;
                        if (want == FFI_INT32 || want == FFI_INT64)
                            ok = (at == JIT_TY_INT);
                        else if (want == FFI_FLOAT32 || want == FFI_FLOAT64)
                            ok = (at == JIT_TY_FLOAT);
                        else if (want == FFI_BOOL)
                            ok = (at == JIT_TY_BOOL);
                        else if (want == FFI_STR) {
                            ok = (at == JIT_TY_NSTR);
                            /* Q8: no owned str result (str-returning call
                               or concat) as a foreign argument; literal /
                               outer param / local only. */
                            if (ok && s->ops[root].family != JOP_VAR &&
                                !(s->ops[root].family == JOP_LIT &&
                                  s->ops[root].subop == JLIT_STR)) ok = 0;
                        } else if (want == FFI_HANDLE) {
                            /* Gate 3a handle lift: loop sites only, and only
                               a read-only handle parameter or the `none`
                               literal (NULL).  Any other expression declines
                               so the VM runs it and reports exact behavior. */
                            const JitOp *aop = &s->ops[root];
                            if (s->kind != JIT_SITE_LOOP) ok = 0;
                            else if (at == JIT_TY_NONE)
                                ok = (aop->family == JOP_LIT &&
                                      aop->subop == JLIT_NONE);
                            else if (at == JIT_TY_HANDLE) {
                                ok = (aop->family == JOP_VAR &&
                                      !jit_site_var_is_local(s, aop->a));
                                if (ok) {
                                    int api = var_param_slot(s, aop->a, params,
                                                             param_count);
                                    if (api < 0 || !params[api].is_handle)
                                        ok = 0;
                                }
                            } else ok = 0;
                        }
#if !BLOOMX_JIT_FLOAT
                        if (want == FFI_FLOAT32 || want == FFI_FLOAT64) ok = 0;
#endif
                        if (!ok) return 0;
                    }
                    int rt;
                    if (call->ffi_ret_type == FFI_INT32 ||
                        call->ffi_ret_type == FFI_INT64)
                        rt = JIT_TY_INT;
                    else if (call->ffi_ret_type == FFI_FLOAT32 ||
                             call->ffi_ret_type == FFI_FLOAT64)
                        rt = JIT_TY_FLOAT;
                    else if (call->ffi_ret_type == FFI_BOOL)
                        rt = JIT_TY_BOOL;
                    else if (call->ffi_ret_type == FFI_STR)
                        rt = JIT_TY_NSTR;
                    else if (call->ffi_ret_type == FFI_NONE)
                        rt = JIT_TY_NONE;
                    else if (call->ffi_ret_type == FFI_HANDLE &&
                             s->kind == JIT_SITE_LOOP)
                        rt = JIT_TY_HANDLE;
                    else
                        return 0;
#if !BLOOMX_JIT_FLOAT
                    if (rt == JIT_TY_FLOAT) return 0;
#endif
                    variant = variant_for_type((uint8_t)rt);
                    break;
                }
                if (call->state == JIT_CALL_NATIVE) {
                    if (s->kind != JIT_SITE_FUNC && s->kind != JIT_SITE_LOOP)
                        return 0;
                    if (!resolve) return 0;
                    uint8_t ats[JIT_MAX_CALL_ARGS];
                    for (int k = 0; k < call->argc; k++) {
                        int root = s->kids[call->args_off + k];
                        if (root >= i) return 0;    /* postfix: args first */
                        int at = jit_tag_type(tags[root]);
                        uint8_t tv = jit_tag_variant(tags[root]);
                        if (at < 0 && tv == JTV_LIST_I) at = JIT_TY_LISTI;
                        else if (at < 0 && tv == JTV_LIST_F) at = JIT_TY_LISTF;
                        /* Item 9c (M4): list arguments are only passed
                           between function-body sites; loop sites keep
                           declining them. */
                        if (s->kind != JIT_SITE_FUNC &&
                            (at == JIT_TY_LISTI || at == JIT_TY_LISTF))
                            return 0;
                        if (at != JIT_TY_INT && at != JIT_TY_FLOAT &&
                            at != JIT_TY_BOOL && at != JIT_TY_LISTI &&
                            at != JIT_TY_LISTF) return 0;
#if !BLOOMX_JIT_FLOAT
                        if (at == JIT_TY_FLOAT || at == JIT_TY_LISTF)
                            return 0;
#endif
                        ats[k] = (uint8_t)at;
                    }
                    int rt = resolve(rctx, (int)op->a, ats,
                                     (int)call->argc);
                    if (rt != JIT_TY_INT && rt != JIT_TY_FLOAT &&
                        rt != JIT_TY_BOOL) return 0;
#if !BLOOMX_JIT_FLOAT
                    if (rt == JIT_TY_FLOAT) return 0;
#endif
                    variant = variant_for_type((uint8_t)rt);
                    break;
                }
                /* Item 9b loop sites, A6 function-body sites. */
                if (s->kind != JIT_SITE_LOOP && s->kind != JIT_SITE_FUNC)
                    return 0;
                if (call->state != JIT_CALL_INLINED) return 0;
                if (s->base_op_count <= 0 ||
                    call->exp_start < s->base_op_count ||
                    call->exp_end > s->op_count ||
                    call->exp_start >= call->exp_end ||
                    call->body_root < call->exp_start ||
                    call->body_root >= call->exp_end)
                    return 0;
                if ((int)call->args_off + (int)call->argc > s->kid_count)
                    return 0;
                for (int k = 0; k < call->argc; k++) {
                    int root = s->kids[call->args_off + k];
                    if (root >= s->base_op_count)
                        return 0;   /* args are caller ops, never body ops */
                    int at = jit_tag_type(tags[root]);
                    /* A6: bool arguments are passed like ints (0/1 in rax)
                       and a bool parameter is a legitimate local type. */
                    if (at != JIT_TY_INT && at != JIT_TY_FLOAT &&
                        at != JIT_TY_BOOL) return 0;
#if !BLOOMX_JIT_FLOAT
                    if (at == JIT_TY_FLOAT) return 0;
#endif
                    int pv = call->param_vars[k];
                    if (pv < 0 || pv >= s->var_count ||
                        !jit_site_var_is_local(s, pv))
                        return 0;
                    if (local_ty[pv] != -1) return 0;
                    local_ty[pv] = at;
                }
                for (int k = call->exp_start; k < call->exp_end; k++)
                    if (!typecheck_one(s, k, params, param_count, tags,
                                       local_ty, resolve, rctx))
                        return 0;
                int rt = -1;
                for (int k = call->exp_start; k < call->exp_end; k++) {
                    if (s->ops[k].family != JOP_RET) continue;
                    int t = jit_tag_type(tags[k]);
                    if (t != JIT_TY_INT && t != JIT_TY_FLOAT &&
                        t != JIT_TY_BOOL) return 0;
                    if (rt < 0) rt = t;
                    else if (rt != t) return 0;
                }
                if (rt < 0) return 0;
                variant = variant_for_type(rt);
                break;
            }

            default:
                return 0;
        }

        tags[i] = jit_tag(op->family, variant);
    }
    return 1;
}

int jit_site_typecheck(const JitSite *s, const JitMathParam *params,
                       int param_count, uint16_t *tags) {
    return jit_site_typecheck_ex(s, params, param_count, tags, NULL, NULL);
}

int jit_site_typecheck_ex(const JitSite *s, const JitMathParam *params,
                          int param_count, uint16_t *tags,
                          JitCallResolveFn resolve, void *rctx) {
    if (!s || !tags || param_count < 0 || param_count > JIT_MAX_PARAMS) return 0;

    /* Types of loop-body locals (item 4), recorded when their JOP_LETX op is
       checked; ops are in post-order, so the initializer (and everything a
       later statement could use) is already typed when it is needed. */
    int local_ty[JIT_MAX_PARAMS];
    for (int k = 0; k < JIT_MAX_PARAMS; k++) local_ty[k] = -1;
    memset(tags, 0, (size_t)s->op_count * sizeof(uint16_t));

    /* Item 9b: the op stream is the base ops (built from the loop AST)
       followed by inline bodies appended at the first native entry.  The
       base pass types each expansion range from its JOP_CALL op, so only the
       base ops are walked here. */
    int base = s->base_op_count > 0 ? s->base_op_count : s->op_count;
    if (base > s->op_count) return 0;
    /* A1: every try/catch catch variable is a native local holding the
       caught message string; its type is known before its catch block ops
       are walked (the JOP_TRY op itself comes after both blocks). */
    for (int i = 0; i < base; i++) {
        if (s->ops[i].family != JOP_TRY) continue;
        int cv = s->ops[i].b;
        if (cv < 0 || cv >= s->var_count || !jit_site_var_is_local(s, cv))
            return 0;
        if (local_ty[cv] != -1) return 0;
        local_ty[cv] = JIT_TY_STR;
    }
    for (int i = 0; i < base; i++)
        if (!typecheck_one(s, i, params, param_count, tags, local_ty,
                           resolve, rctx)) return 0;

    /* Item 9c (M1): a function body must return a value on every path and
       every `<~ expr` must produce the same int/float/bool type.
       Gate 4: str and none are also allowed; a mix of str and none returns
       is treated as str (native NULL bits mean none). */
    if (s->kind == JIT_SITE_FUNC) {
        int rt = -1;
        for (int i = 0; i < base; i++) {
            if (s->ops[i].family != JOP_RET) continue;
            int t = jit_tag_type(tags[i]);
            if (t != JIT_TY_INT && t != JIT_TY_FLOAT &&
                t != JIT_TY_BOOL && t != JIT_TY_NSTR && t != JIT_TY_NONE)
                return 0;
            if (rt < 0) rt = t;
            else if (rt != t) {
                int mixed = (rt == JIT_TY_NSTR || rt == JIT_TY_NONE) &&
                            (t == JIT_TY_NSTR || t == JIT_TY_NONE);
                if (!mixed) return 0;
                rt = JIT_TY_NSTR;
            }
        }
        if (rt < 0) return 0;
    }
    return 1;
}
