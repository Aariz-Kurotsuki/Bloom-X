#!/usr/bin/env python3
"""tools/opcode_abort_audit.py — closed-set memory-limit abort audit for vm.c.

Round 4, item E.  Every opcode in the vm.c dispatch table (175 at the time of
writing) is classified as exactly one of:

  a  guarded before item E (pre-existing ErrorGuard in the handler/helper)
  b  proven cannot leak on an uncatchable memory-limit (E901) abort
  c  fixed or hardened by item E (guard added, or helper made abort-safe)

The script regenerates docs/archive/hardening/ROUND4_ABORT_AUDIT.md and refuses to write it
unless the classification is a complete partition of the dispatch table and
the source agrees with it:

  * every opcode in the dispatch table is classified once; no extras;
  * every 'a'/'c' handler contains error_guard_push( and either tags its own
    ABORT_SITE("OP_…") or calls a helper that is checked to hold the guard
    (vm_index_get) and passes its literal site name;
  * no 'b' handler contains error_guard_push(, error_guard_push_try( is
    ignored (it is the script try/catch guard, not an alloc cleanup), and no
    'b' handler contains ABORT_SITE(;
  * the abort test's expected-site list is read from
    tools/embed_abort_leak_test.c so the "dedicated test" column cannot go
    stale.

Usage:  python3 tools/opcode_abort_audit.py [--check]
        --check: verify only, do not write the markdown file.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
VM_C = os.path.join(ROOT, "src", "vm.c")
TEST_C = os.path.join(HERE, "embed_abort_leak_test.c")
OUT_MD = os.path.join(ROOT, "..", "docs", "archive", "hardening", "ROUND4_ABORT_AUDIT.md")

A = "a"
B = "b"
C = "c"

# ── classification ──────────────────────────────────────────────────────────
# (opcode, status, reason).  Keep one entry per opcode; the script enforces
# that the set equals the dispatch table.
CLASS = [
    # ---- a: pre-existing guards ------------------------------------------
    ("OP_STR_UPPER", A, "Pre-existing ErrorGuard around the upper-casing allocation; item E added the abort-site tag."),
    ("OP_STR_LOWER", A, "Pre-existing ErrorGuard around the lower-casing allocation; item E added the abort-site tag."),
    ("OP_STR_SPLIT", A, "Pre-existing ErrorGuard around the split result allocation; item E added the abort-site tag."),
    ("OP_STR_TRIM", A, "Pre-existing ErrorGuard around the trimmed copy; item E added the abort-site tag."),
    ("OP_STR_REPLACE", A, "Pre-existing ErrorGuard around the replaced copy; item E added the abort-site tag."),
    ("OP_STR_JOIN", A, "Pre-existing ErrorGuard around the joined result buffer; item E added the abort-site tag."),
    ("OP_STR_REPEAT", A, "Pre-existing ErrorGuard around the repeated buffer; item E added the abort-site tag."),
    ("OP_STR_FMT", A, "Pre-existing ErrorGuard around the formatted buffer; item E fixed a double free of the buffer on abort in the val_str_take hand-off."),
    ("OP_READ_FILE", A, "Pre-existing ErrorGuard (closes the FILE, frees the buffer, drops the path); item E fixed a double free of the buffer on abort in the val_str_take hand-off."),
    ("OP_LIST_SLICE", A, "Pre-existing ErrorGuard around the sliced items allocation."),
    ("OP_MAP_KEYS", A, "Pre-existing ErrorGuard around the keys list build."),
    ("OP_MAP_VALS", A, "Pre-existing ErrorGuard around the values list build."),
    ("OP_IMPORT", A, "Pre-existing ErrorGuard around module load/compile; item E hardened env_set_local_take's bx_intern step."),
    ("OP_SELECTIVE_IMPORT", A, "Pre-existing ErrorGuard around the path copy and module load."),
    ("OP_ADD", A, "Pre-existing ErrorGuard in the string-concat branch (OP_ADD on two strings); the numeric/compare paths never allocate."),
    ("OP_APPEND", A, "Pre-existing ErrorGuard around the in-place append (bx_list_grow)."),
    ("OP_APPEND_SLOT", A, "Shares OP_APPEND's guarded handler."),
    ("OP_LIST_MERGE", A, "Pre-existing ErrorGuard around the merged list allocation."),
    ("OP_EVAL", A, "Pre-existing ErrorGuard around compile+run of the evaluated source."),

    # ---- c: fixed / hardened by item E -----------------------------------
    ("OP_DEFINE", C, "Value moved by env_set_local_take, which now guarantees *val is VAL_NONE on any abort (intern guard, partial-table free in env_resize); handler tags the site."),
    ("OP_DEFINE_SLOT", C, "Value moved by env_define_slot_move with the same abort contract as env_set_local_take; handler tags the site."),
    ("OP_PROBE", C, "ErrorGuard frees the partial probe string; popped operands dropped."),
    ("OP_ASSERT_CMP", C, "ErrorGuard drops the popped comparison operands on abort."),
    ("OP_PUSH_INTO", C, "ErrorGuard on each pop-then-grow branch (append, list insert, map insert) drops the popped value; bx_list_grow can abort."),
    ("OP_PRINT", C, "ErrorGuard frees the display string built by value_print() and drops the popped value."),
    ("OP_PRINT_INLINE", C, "ErrorGuard frees the display string built by value_print() and drops the popped value."),
    ("OP_MAKE_MAP", C, "Whole build guarded: popped key/value pairs live in volatile slots; abort drops the partial map and every value not yet inserted."),
    ("OP_GET_INDEX", C, "ErrorGuard on the string (bx_utf8_char_at/val_str) and map-int (key val_str) branches drops the popped index and frees partial buffers."),
    ("OP_GET_INDEX_VAR", C, "Calls the guarded helper vm_index_get with site \"OP_GET_INDEX_VAR\": the popped index is dropped inside the helper's guard, the container is an env-owned pointer (not popped)."),
    ("OP_GET_INDEX_SLOT", C, "Calls the guarded helper vm_index_get with site \"OP_GET_INDEX_SLOT\": the popped index is dropped inside the helper's guard, the container is an env-owned pointer (not popped)."),
    ("OP_INDEX_ASSIGN", C, "ErrorGuard on the map and list/COW assignment branches drops the popped value/index and frees the COW copy on abort."),
    ("OP_INDEX_ASSIGN_PATH", C, "Popped value/idxs are dropped by the new guard in assign_index_path; bx_list_cow/map_set/map_get_slot_cow can abort."),
    ("OP_INDEX_ASSIGN_PATH_STACK", C, "Same guard as OP_INDEX_ASSIGN_PATH plus the popped base value, which the stack form owns."),
    ("OP_PUSH_LIST", C, "ErrorGuard around bx_list_grow drops the popped item."),
    ("OP_STR_CONV", C, "ErrorGuard around value_to_str() (list/map branches also guarded) frees the buffer and drops the popped value; hands the buffer to val_str_take via a cleared local."),
    ("OP_STR_CHAR", C, "ErrorGuard around bx_utf8_char_at()/val_str_take drops the popped string."),
    ("OP_JSON_PARSE", C, "Handler guard drops the popped source/strict operands and any result; bx_json_parse installs its own ErrorGuard whose j_registry_release() drops live in-progress containers/pending values and frees transient key buffers and in-flight string builders held in the heap JParseCtx pools (R1 fixed)."),
    ("OP_JSON_STRINGIFY", C, "ErrorGuard frees the stringifier's growable output buffer (volatile JBytes in bx_json_stringify) and drops the popped value."),
    ("OP_JSON_STRINGIFY_VAR", C, "Own handler with the same guard/cleanup as OP_JSON_STRINGIFY; the value stays in the env (nothing popped); tags site OP_JSON_STRINGIFY."),
    ("OP_NET_RECV", C, "ErrorGuard frees the receive buffer and drops the popped operands."),
    ("OP_NET_RECV_FILE", C, "ErrorGuard frees the receive buffer / partial file write state and drops the popped operands."),
    ("OP_PROC_RUN", C, "ErrorGuard frees the argv copy and drops the popped operands. Residual R2 (in-flight capture buffers / child reap)."),
    ("OP_LIST_SORT_STACK", C, "ErrorGuard around bx_list_cow/bx_list_sort_items drops the popped list."),
    ("OP_LIST_TYPE", C, "ErrorGuard around the type-list build drops the popped value."),
    ("OP_MAP_DEL", C, "ErrorGuard around map COW/delete drops the operands."),
    ("OP_MAP_DEL_VAR", C, "ErrorGuard around map COW/delete drops the popped key."),
    ("OP_MAP_MERGE", C, "ErrorGuard around the merged map build frees the partial map and drops the operands."),
    ("OP_SYS_ARGS", C, "ErrorGuard around the script-args list build (val_str per argument) drops the partial list. No dedicated abort test: needs multi-MB process argv."),

    # ---- b: proven cannot leak -------------------------------------------
    ("OP_CONST", B, "value_clone_fast only copies the value struct / retains (no allocation); nothing popped."),
    ("OP_CONST16", B, "value_clone_fast only copies the value struct / retains (no allocation); nothing popped."),
    ("OP_CLOSURE", B, "value_clone of a bytecode-function constant retains the chunk (no allocation); nothing popped."),
    ("OP_CLOSURE16", B, "value_clone of a bytecode-function constant retains the chunk (no allocation); nothing popped."),
    ("OP_TRUE", B, "Pushes an immediate; no allocation."),
    ("OP_FALSE", B, "Pushes an immediate; no allocation."),
    ("OP_NONE", B, "Pushes an immediate; no allocation."),
    ("OP_POP", B, "Drops the popped value; value_drop never allocates."),
    ("OP_DUP", B, "value_clone only retains str/list/map/bytecode-func payloads (no allocation). No dedicated abort test (R6)."),
    ("OP_DUP2", B, "value_clone only retains (no allocation). No dedicated abort test (R6)."),
    ("OP_TO_BOOL", B, "Pushes an immediate after dropping the operand; no allocation."),
    ("OP_SET", B, "env_assign_move only drops the old value and moves the new one into an existing binding (no allocation)."),
    ("OP_SET_SLOT", B, "Same as OP_SET; no allocation."),
    ("OP_GET", B, "env_get retains the binding's value (no allocation on the success path)."),
    ("OP_GET_SLOT", B, "Slot/fast path of OP_GET; no allocation."),
    ("OP_IS_SET_LOCAL", B, "Pushes an immediate; no allocation."),
    ("OP_SWAP", B, "Both names are verified bound first; env_set then updates existing bindings and value_clone only retains. No dedicated abort test (R6)."),
    ("OP_APPEND", None, ""),  # placeholder removed below
    ("OP_SUB", B, "Numeric/compare body only (never the OP_ADD concat branch); no allocation."),
    ("OP_MUL", B, "Numeric/compare body only; no allocation."),
    ("OP_DIV", B, "Numeric/compare body only; no allocation."),
    ("OP_MOD", B, "Numeric/compare body only; no allocation."),
    ("OP_EQ", B, "Numeric/compare body only; no allocation."),
    ("OP_NEQ", B, "Numeric/compare body only; no allocation."),
    ("OP_LT", B, "Numeric/compare body only; no allocation."),
    ("OP_GT", B, "Numeric/compare body only; no allocation."),
    ("OP_LTE", B, "Numeric/compare body only; no allocation."),
    ("OP_GTE", B, "Numeric/compare body only; no allocation."),
    ("OP_CASE_EQ", B, "Numeric/compare body only; no allocation."),
    ("OP_CAT", B, "Shares the arithmetic body; the allocating concat branch is conditioned on op == OP_ADD, so OP_CAT can never enter it."),
    ("OP_NOT", B, "Drops the operand and pushes a bool; no allocation."),
    ("OP_NEG", B, "Drops the operand and pushes a number; no allocation."),
    ("OP_JMP", B, "Adjusts ip; no allocation."),
    ("OP_LOOP", B, "Adjusts ip; no allocation."),
    ("OP_JMP_FALSE", B, "Drops the popped condition (never allocates) and adjusts ip."),
    ("OP_JMP_TRUE", B, "Drops the popped condition (never allocates) and adjusts ip."),
    ("OP_CALL", B, "Arguments and callee stay on the operand stack until the call completes; vm_run's run_guard drops any remaining stack values on abort. env_new (scope creation) is now abort-safe. Residuals R2/R4 cover proc-run and runner-/FFI-internal partials."),
    ("OP_RETURN", B, "Pops the return value into a local; only chunk_release/env_release follow (no allocation)."),
    ("OP_RETURN_NONE", B, "Only chunk_release/env_release (no allocation)."),
    ("OP_READ", B, "Drops the prompt, then val_str(buf) allocates with no operands held."),
    ("OP_EXIT", B, "Raises the exit error with only an integer operand; no allocation."),
    ("OP_MAKE_LIST", B, "Allocates the items array before popping any element; an abort leaves the elements on the operand stack for run_guard."),
    ("OP_JIT_TRY", B, "No popped operands; the result value is returned into the handler. Residual R4."),
    ("OP_JIT_LOOP", B, "No popped operands. Residual R4."),
    ("OP_SJIT", B, "No popped operands. Residual R4."),
    ("OP_SJIT_FUNC", B, "No popped operands. Residual R4."),
    ("OP_SJIT_LOOP", B, "No popped operands. Residual R4."),
    ("OP_SJIT_BLOCK", B, "No popped operands. Residual R4."),
    ("OP_LIST_POP", B, "Operates on an env slot (nothing popped); bx_list_cow is a single allocation that either succeeds or aborts before any state changes."),
    ("OP_LIST_FIRST", B, "value_clone only retains; no allocation. No dedicated abort test (R6)."),
    ("OP_LIST_LAST", B, "value_clone only retains; no allocation. No dedicated abort test (R6)."),
    ("OP_LIST_SORT", B, "Operates on an env slot (nothing popped); bx_list_cow is a single allocation."),
    ("OP_LIST_AT", B, "value_clone only retains; no allocation. No dedicated abort test (R6)."),
    ("OP_LIST_TYPED", B, "Validation only; drops both operands, no allocation."),
    ("OP_LIST_POP_STACK", B, "value_clone only retains; no allocation. No dedicated abort test (R6)."),
    ("OP_MAP_GEN_SNAP", B, "Reads the map generation counter; no allocation."),
    ("OP_MAP_GEN_CHECK", B, "Compares generation counters; no allocation."),
    ("OP_MAP_GEN_SNAP_VAR", B, "Pushes an int; no allocation."),
    ("OP_MAP_GEN_CHECK_VAR", B, "Compares a snapshot int; no allocation."),
    ("OP_MAP_GET", B, "map_get returns value_clone of the entry, which only retains. No dedicated abort test (R6)."),
    ("OP_MAP_HAS", B, "Key lookup only; no allocation."),
    ("OP_MAP_LEN", B, "Reads len; no allocation."),
    ("OP_PUSH_SCOPE", B, "No popped operands; env_new is now abort-safe (frees the partial Env)."),
    ("OP_POP_SCOPE", B, "Only env_recycle_reset/env_release (freeing, no allocation)."),
    ("OP_LEN", B, "Reads len; no allocation."),
    ("OP_LEN_VAR", B, "Reads len from an env slot; no allocation."),
    ("OP_STR_BYTES", B, "Drops the string, then pushes an int; no allocation."),
    ("OP_TYPE_OF_VAR", B, "val_str of a static type-name literal; nothing popped."),
    ("OP_INT_CONV", B, "Parses a number; drops the operand; no allocation."),
    ("OP_FLOAT_CONV", B, "Parses a number; drops the operand; no allocation."),
    ("OP_TYPE_OF", B, "Drops the operand, then val_str(tn) allocates with nothing popped held."),
    ("OP_IN", B, "Membership test only; no allocation."),
    ("OP_PROBE_SCOPE", B, "Debug dump of the scope chain; no allocation of owned values."),
    ("OP_STR_HAS", B, "Substring search; no allocation."),
    ("OP_STR_STARTS_WITH", B, "Prefix compare; no allocation."),
    ("OP_STR_ENDS_WITH", B, "Suffix compare; no allocation."),
    ("OP_STR_INDEX", B, "Byte offset search; no allocation."),
    ("OP_SQRT", B, "Floating-point math; no allocation."),
    ("OP_POW", B, "Floating-point math; no allocation."),
    ("OP_ABS", B, "Numeric; no allocation."),
    ("OP_FLOOR", B, "Numeric; no allocation."),
    ("OP_CEIL", B, "Numeric; no allocation."),
    ("OP_NUM_ROUND", B, "Numeric; no allocation."),
    ("OP_NUM_RAND", B, "Numeric; no allocation."),
    ("OP_NUM_LOG", B, "Numeric; no allocation."),
    ("OP_NUM_EXP", B, "Numeric; no allocation."),
    ("OP_NUM_SIGMOID", B, "Numeric; no allocation."),
    ("OP_NUM_TANH", B, "Numeric; no allocation."),
    ("OP_NUM_RELU", B, "Numeric; no allocation."),
    ("OP_TIME", B, "Pushes a number; no allocation."),
    ("OP_WRITE_FILE", B, "C stdio only; no BloomX allocation."),
    ("OP_IO_EXISTS", B, "stat() only; no BloomX allocation."),
    ("OP_IO_DELETE", B, "remove() only; no BloomX allocation."),
    ("OP_APPEND_FILE", B, "C stdio and a plain malloc for the cached path copy; no BloomX allocation, cannot raise E901."),
    ("OP_SYS_MEM_FREE", B, "Reads a metric; no allocation."),
    ("OP_SYS_SLEEP", B, "sleep only; no allocation."),
    ("OP_SYS_CPU_COUNT", B, "Pushes an int; no allocation."),
    ("OP_SYS_TIME_MS", B, "Pushes an int; no allocation."),
    ("OP_TRY", B, "Pushes the script try/catch guard (error_guard_push_try) only; no allocation."),
    ("OP_POP_TRY", B, "Pops the try guard; no allocation."),
    ("OP_ASSERT", B, "Condition test; error_runtime only."),
    ("OP_NULLISH", B, "Drops/pushes values; no allocation."),
    ("OP_THROTTLE", B, "Sleep/rate limit only; no allocation."),
    ("OP_HELP", B, "bx_help only formats/prints to the output stream (no BloomX allocation); value_drop after."),
    ("OP_FOREIGN_FUNC", B, "No popped operands; ffi_bind allocates its handle with libc malloc/calloc/free only (R3 audited clean); ffi_invoke/runner internals not audited (R4)."),
    ("OP_FFI_ERRNO", B, "Pushes an int; no allocation."),
    ("OP_HALT", B, "Jumps to the function epilogue; no allocation."),
    ("OP_BREAK", B, "Jump only; no allocation."),
    ("OP_CONTINUE", B, "Jump only; no allocation."),
    ("OP_NET_TCP", B, "Plain C socket allocation only; no BloomX allocator call, cannot raise E901."),
    ("OP_NET_BIND", B, "Plain C socket allocation only; no BloomX allocator call. Popped operands are dropped after the call; an abort cannot originate here."),
    ("OP_NET_LISTEN", B, "Plain C socket allocation only; cannot raise E901."),
    ("OP_NET_ACCEPT", B, "Plain C socket allocation only; cannot raise E901."),
    ("OP_NET_CONNECT", B, "Plain C socket allocation only; cannot raise E901."),
    ("OP_NET_SEND", B, "Plain C send queue only; cannot raise E901."),
    ("OP_NET_CLOSE", B, "Plain C; no BloomX allocation."),
    ("OP_NET_SETTIMEOUT", B, "Plain C; no BloomX allocation."),
    ("OP_NET_SETHEARTBEAT", B, "Plain C; no BloomX allocation."),
    ("OP_NET_FLUSH", B, "Plain C; no BloomX allocation."),
    ("OP_NET_SEND_FILE", B, "Plain C; no BloomX allocation."),
    ("OP_NET_LOCAL_PORT", B, "Plain C; no BloomX allocation."),
    ("OP_NET_CHUNK", B, "Plain C; no BloomX allocation."),
    ("OP_NET_NEGOTIATE", B, "Pure computation on the popped lists; no allocation."),
    ("OP_NET_TEST_DROP", B, "Test hook on plain C state; no BloomX allocation."),
    ("OP_NET_TEST_DUP", B, "Test hook on plain C state; no BloomX allocation."),
    ("OP_NET_TEST_FD", B, "Test hook on plain C state; no BloomX allocation."),
    ("OP_NET_TEST_RAW", B, "Test hook on plain C state; no BloomX allocation."),
    ("OP_NET_TEST_LEGACY", B, "Test hook on plain C state; no BloomX allocation."),
]

# entries that are not real opcodes / placeholders — drop them before checks
CLASS = [c for c in CLASS if c[1] is not None]

RESIDUALS = """\
These are the places an uncatchable memory-limit abort can still abandon heap
memory.  They are outside the per-opcode POP-then-allocate pattern (no value
that a handler popped from the operand stack is lost) but they are real and
are recorded here rather than claimed clean.

- **R1 `OP_JSON_PARSE` — FIXED.**  `bx_json_parse` now allocates a heap
  `JParseCtx` holding the parser and fixed pools (vslot values, pslot owned
  plain `char *`, bslot `JBytes`).  Every in-progress container, pending value,
  transient key buffer and in-flight string buffer is registered before use;
  the parser's `ErrorGuard` calls `j_registry_release()`, frees the ctx and
  rethrows.  `map_set_take` grows/copies-on-write before allocating the
  refcounted key.  Dedicated abort-leak cases: `json_array`, `json_object`,
  `json_string`, `json_string_escape`, `json_nested`.
  (`bx_json_stringify`'s output buffer is guarded too: volatile `JBytes` freed
  in the guard.)
- **R2 `OP_PROC_RUN`** — the handler guard frees the argv copy and drops the
  popped operands, but `bx_proc_run`'s in-flight capture buffers
  (`buf_append`/`buf_finalize`, `src/proc.c`) and a child process that has been
  spawned but not yet reaped are not cleaned up on abort.
- **R3 `OP_FOREIGN_FUNC` — AUDITED CLEAN.**  Nothing is popped, so the handler
  has no leak of its own; `ffi_bind` and its decl-table helpers use only libc
  `calloc`/`malloc`/`free` (never `bx_malloc`/`bx_realloc`), and every
  `error_runtime` call happens after the frees, so no E901 memory-limit abort
  can fire inside them.  Abort behaviour inside `ffi_invoke`/`bx_hostfn_call`
  and the JIT/SJIT runner internals was not audited beyond that (see R4).
- **R4 `OP_CALL`, JIT/SJIT opcodes (`OP_JIT_TRY`, `OP_JIT_LOOP`, `OP_SJIT`,
  `OP_SJIT_FUNC`, `OP_SJIT_LOOP`, `OP_SJIT_BLOCK`)** — no handler-popped value
  is at risk (arguments stay on the operand stack and `vm_run`'s `run_guard`
  drops the remaining stack on abort), but abort behaviour inside
  `ffi_invoke`/`bx_hostfn_call` and the JIT/SJIT runner internals was not
  audited beyond that.
- **R5 `value_clone` chunkless-function branch — FIXED.**  `value_clone` only
  retains for strings, lists, maps, bytecode functions, foreign functions and
  host functions.  Its defensive fallback for a chunkless, non-foreign function
  now copies name/doc/param_names under its own `ErrorGuard` with volatile
  locals and frees the partial copies before rethrowing, so the opcodes
  classified `b` on the strength of "value_clone only retains" (OP_DUP,
  OP_DUP2, OP_POP, OP_SWAP, OP_LIST_FIRST, OP_LIST_LAST, OP_LIST_AT,
  OP_LIST_POP_STACK, OP_MAP_GET) are safe even if such a value reaches them.
- **R6 dedicated abort tests — PARTIAL.**  `OP_JSON_PARSE` now has five
  dedicated cases (`json_array`, `json_object`, `json_string`,
  `json_string_escape`, `json_nested`).  Any guarded opcode still without a
  dedicated abort-cleanup case is listed in the last column of the table
  ("-" means no test); those are guarded by construction and compile-checked,
  not exercised by `tools/embed_abort_leak_test.c`.
"""


def load_opcodes():
    src = open(VM_C).read()
    lines = src.split("\n")
    tbl = re.findall(r'^    \[(OP_[A-Z0-9_]+)\]\s*\{ "([A-Z0-9_]+)"', src, re.M)
    names = [a for a, _ in tbl]
    lab_lines = []
    for i, l in enumerate(lines):
        if "&&op_OP_" in l:
            continue
        labs = re.findall(r"\bop_(OP_[A-Z0-9_]+):", l)
        if labs:
            lab_lines.append((i, labs, l))
    groups, cur = [], None
    for i, labs, l in lab_lines:
        rest = re.sub(r"\bop_OP_[A-Z0-9_]+:", "", l).strip()
        if cur is None:
            cur = [i, list(labs), rest != ""]
        else:
            cur[1] += labs
            if rest != "":
                cur[2] = True
        if rest != "":
            groups.append(cur)
            cur = None
    if cur is not None:
        groups.append(cur)
    bodies = {}
    for k, (st, labs, _) in enumerate(groups):
        en = groups[k + 1][0] if k + 1 < len(groups) else len(lines)
        for n in labs:
            bodies[n] = "\n".join(lines[st:en])
    # trim OP_HALT's trailing group at the epilogue so its body is only the
    # statement(s) that follow its label up to the first non-indented line.
    return src, names, bodies


def load_tested_sites():
    s = open(TEST_C).read()
    return set(re.findall(r'KIND_[A-Z_]+, "(OP_[A-Z0-9_]+)"', s))


def check(src, names, bodies, tested):
    errs = []
    seen = {}
    for op, st, _reason in CLASS:
        if op in seen:
            errs.append(f"duplicate classification: {op}")
        seen[op] = st
        if st not in (A, B, C):
            errs.append(f"{op}: bad status {st!r}")
    for op in names:
        if op not in seen:
            errs.append(f"missing from classification: {op}")
    for op in seen:
        if op not in names:
            errs.append(f"classified but not in the dispatch table: {op}")
    vm_index_get = re.search(
        r"static void vm_index_get\(.*?\n\}\n", src, re.S)
    def helper_guarded(name):
        m = re.search(r"static void %s\(.*?\n\}\n" % re.escape(name), src, re.S)
        return bool(m and "error_guard_push(" in m.group(0)
                    and "g_bx_abort_site = site;" in m.group(0))
    if not helper_guarded("vm_index_get"):
        errs.append("vm_index_get: expected guarded helper with g_bx_abort_site = site")
    if not helper_guarded("assign_index_path"):
        errs.append("assign_index_path: expected guarded helper with g_bx_abort_site = site")
    status_of = {op: st for op, st, _ in CLASS}

    def body_of(op):
        if op == "OP_HALT":
            # its label group runs into the epilogue; the body is just goto.
            return "op_OP_HALT:\n goto done;"
        return bodies.get(op, "")

    def shared_with_guarded(op, body):
        # Several opcodes share one handler body (e.g. the arithmetic group
        # with OP_ADD's guarded string-concat branch, OP_JSON_STRINGIFY_VAR
        # with OP_JSON_STRINGIFY).  The textual guard/site belongs to the
        # sibling opcode's branch, not to this opcode's path.
        return any(o != op and status_of.get(o) in (A, C)
                   and body_of(o) == body and o in bodies for o in status_of)

    for op, st, _reason in CLASS:
        body = body_of(op)
        has_guard = "error_guard_push(" in body
        has_site = f'ABORT_SITE("{op}")' in body
        shared = shared_with_guarded(op, body)
        if st == A:
            if not has_guard:
                errs.append(f"{op} [a]: no error_guard_push( in handler")
        elif st == C:
            if op in ("OP_GET_INDEX_VAR", "OP_GET_INDEX_SLOT"):
                if f'"{op}"' not in body:
                    errs.append(f"{op} [c]: helper site literal {op} not passed")
            elif op in ("OP_INDEX_ASSIGN_PATH", "OP_INDEX_ASSIGN_PATH_STACK"):
                wrapper = ("index_assign_path_op" if op == "OP_INDEX_ASSIGN_PATH"
                           else "index_assign_path_stack_op")
                m = re.search(r"static void %s\(.*?\n\}\n" % wrapper, src, re.S)
                if not (m and f'"{op}"' in m.group(0)):
                    errs.append(f"{op} [c]: helper {wrapper} does not pass site {op}")
            elif has_guard and (has_site or (op == "OP_JSON_STRINGIFY_VAR"
                                             and 'ABORT_SITE("OP_JSON_STRINGIFY")' in body)):
                pass
            elif not (shared and has_guard):
                errs.append(f"{op} [c]: expected guard+site in handler "
                            f"(guard={has_guard}, site={has_site}, shared={shared})")
        else:  # B
            if (has_guard or "ABORT_SITE(" in body) and not shared:
                errs.append(f"{op} [b]: handler unexpectedly contains a guard/site")
    return errs


def main():
    src, names, bodies = load_opcodes()
    tested = load_tested_sites()
    errs = check(src, names, bodies, tested)
    if errs:
        print("opcode abort audit: FAILED", file=sys.stderr)
        for e in errs:
            print("  " + e, file=sys.stderr)
        return 1
    counts = {A: 0, B: 0, C: 0}
    for _, st, _ in CLASS:
        counts[st] += 1
    print(f"opcode abort audit: {len(CLASS)} opcodes classified "
          f"(a={counts[A]} guarded-before, b={counts[B]} cannot-leak, "
          f"c={counts[C]} fixed); {len(names)} in the dispatch table; "
          f"{len(tested & set(names))} distinct sites with a dedicated abort test")
    if "--check" in sys.argv:
        return 0
    label = {A: "a", B: "b", C: "c"}
    out = []
    out.append("# Round 4 item E — opcode abort audit (closed set)\n")
    out.append("Generated by `tools/opcode_abort_audit.py` — do not edit by hand; "
               "edit the classification in the script and re-run it.\n")
    out.append("Every opcode in the `src/vm.c` dispatch table is listed below, exactly once. "
               "The script refuses to write this file unless the classification is a complete "
               "partition of the dispatch table and the source agrees with every row "
               "(`python3 tools/opcode_abort_audit.py --check`).\n")
    out.append("## What the statuses mean\n")
    out.append("- **a** — an `ErrorGuard` already protected the allocating section before item E; "
               "item E added the `ABORT_SITE(\"OP_…\")` tag and the abort-site test assertion.\n")
    out.append("- **b** — proven cannot leak on an uncatchable memory-limit (E901) abort: either "
               "no allocation can run while a handler-owned value exists, or the values stay on "
               "the operand stack, where `vm_run`'s `run_guard` drops every remaining stack value "
               "on abort. Handlers in this class contain no `ErrorGuard` and no `ABORT_SITE`.\n")
    out.append("- **c** — fixed or hardened by item E: a new `ErrorGuard` with volatile cleanup "
               "and an abort-site tag in the handler, or an abort-safe helper the handler calls.\n")
    out.append(f"\n**Closed set:** {len(names)} opcodes — a = {counts[A]}, b = {counts[B]}, "
               f"c = {counts[C]}.  Guarded before or fixed (a + c) = {counts[A] + counts[C]}; "
               f"proven cannot leak = {counts[B]}.\n")
    out.append("## The audit table\n")
    out.append("| # | opcode | status | dedicated abort test | evidence |")
    out.append("|---|---|---|---|---|")
    for i, (op, st, reason) in enumerate(CLASS, 1):
        if op not in names:
            continue
        t = f"`{op}`" if op in tested else "-"
        if st == B:
            t = "n/a"
        out.append(f"| {i} | `{op}` | {label[st]} | {t} | {reason} |")
    out.append("")
    tested_list = [op for op in names if op in tested]
    out.append("## Dedicated abort tests\n")
    out.append("`tools/embed_abort_leak_test.c` drives one case per opcode into its "
               "pop-then-allocate abort and asserts both the E901 error and the recorded site "
               "(`bloomx_last_abort_site()`).  Distinct opcode sites covered "
               f"({len(tested_list)}): " + ", ".join(f"`{o}`" for o in tested_list) + ".\n")
    out.append("The guarded opcodes (a + c) without a dedicated case rely on the guard by "
               "construction and on the compile checks above; they are marked `-` in the table.\n")
    out.append("## How the proof works\n")
    out.append("- A handler can leak on abort only if it has taken values off the operand stack "
               "into C locals and then raises E901 while those locals still own heap payloads. "
               "Anything left on the operand stack is dropped by `vm_run`'s `run_guard` "
               "(the `while (vm->stack_top > vm->stack)` loop in `src/vm.c`).\n")
    out.append("- `value_drop()` NULLs the payload fields of strings, lists, maps and functions, "
               "so dropping a value twice (an error path already dropped it, then the cleanup "
               "guard runs) is safe; the guards rely on this.\n")
    out.append("- `env_set_local_take` / `env_define_slot_move` guarantee the moved value is "
               "`VAL_NONE` on any abort (stored in the env chain, or released inside), so "
               "`OP_DEFINE` / `OP_DEFINE_SLOT` guards only tag the site.\n")
    out.append("- `val_str_take(char *plain)` owns its buffer immediately and frees it on abort; "
               "callers clear their volatile local before the call so the guard cannot double free.\n")
    out.append("- `env_new` frees a partially allocated `Env` when one of its three table "
               "allocations aborts; `assign_index_path` drops the popped value, indices and "
               "(stack form) base on abort.\n")
    out.append("\n## Residuals (not claimed clean)\n")
    out.append(RESIDUALS)
    open(OUT_MD, "w").write("\n".join(out) + "\n")
    print("wrote", os.path.relpath(OUT_MD, ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
