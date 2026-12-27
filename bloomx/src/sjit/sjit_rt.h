/* sjit/sjit_rt.h — runtime helpers called by SJIT native code (Stage 1).
 *
 * Every helper mirrors the bytecode VM's implementation of the same string
 * operation exactly (same allocation helpers, same byte/character rules, same
 * error text), so native results and errors stay byte-identical.  Strings are
 * refcounted char* buffers (value.h); helpers returning char* return a newly
 * owned reference.  Inputs are borrowed: the caller releases its own
 * temporaries after the call.
 */
#ifndef BLOOMX_SJIT_RT_H
#define BLOOMX_SJIT_RT_H

#include "../value.h"
#include "sjit.h"

char *sjit_rt_concat(const char *a, const char *b);
char *sjit_rt_concat_n(const char *const *parts, long long n);
char *sjit_rt_upper(const char *s);
char *sjit_rt_lower(const char *s);
char *sjit_rt_trim(const char *s);
int   sjit_rt_strcmp(const char *a, const char *b);   /* <0, 0, >0 like strcmp */
long long sjit_rt_len_str(const char *s);
char *sjit_rt_from_int(long long v);
char *sjit_rt_from_float(double v);
char *sjit_rt_from_bool(long long b);
/* Polish 4: record a VM-identical arithmetic error message and the VM-exact
   numeric comparison (int/float/mixed, unordered NaN = 2). */
void  sjit_rt_set_err(SjitExec *ex, const char *msg);
long long sjit_rt_num_cmp(long long a_bits, long long a_is_float,
                          long long b_bits, long long b_is_float);
long long sjit_rt_starts_with(const char *s, const char *prefix);
long long sjit_rt_ends_with(const char *s, const char *suffix);
long long sjit_rt_has(const char *s, const char *sub);
long long sjit_rt_index(const char *s, const char *sub);
/* Returns a new owned string, or NULL on error (message placed in ex->err). */
char *sjit_rt_repeat(const char *s, long long n, SjitExec *ex);
void  sjit_rt_split(const char *s, const char *delim, BloomValue *out);
char *sjit_rt_join(const BloomValue *list, const char *sep);
/* Polish 5: VM-exact str.replace (all non-overlapping occurrences; empty
   `old` returns a clone of `s`) and list.slice (negative/clamped indices,
   cloned items, VM-exact error text). */
char *sjit_rt_replace(const char *s, const char *old, const char *nw);
int  sjit_rt_list_slice(const BloomValue *lst, long long start, long long end,
                        BloomValue *out, SjitExec *ex);
/* P4-4: VM-exact list.merge (a's items then b's, cloned) and map.merge (a's
   entries then b's; b wins on a conflict and the key moves to the end, like
   OP_LIST_MERGE / OP_MAP_MERGE).  Error text matches the VM; the result is
   an owned fresh container written into *out. */
int  sjit_rt_list_merge(const BloomValue *a, const BloomValue *b,
                        BloomValue *out, SjitExec *ex);
int  sjit_rt_map_merge(const BloomValue *a, const BloomValue *b,
                       BloomValue *out, SjitExec *ex);

/* List helpers (Stage 3): mirror the VM list opcodes / COW primitives.
   Error-returning helpers return 0 on success, 1 on error (message in
   ex->err); a (type, payload) value is moved into the list only on success. */
void sjit_rt_list_new(BloomValue *dst, long long n);
void sjit_rt_list_set(BloomValue *dst, long long idx, long long type,
                      unsigned long long payload);
int  sjit_rt_list_get(const BloomValue *lst, long long idx, BloomValue *out,
                      SjitExec *ex);
/* Polish 3: UTF-8 code-point read for `cycle each` over a string; mirrors
   vm.c's OP_GET_INDEX_VAR string branch and error text.  Writes an owned
   VAL_STR into *out on success. */
int  sjit_rt_str_get(const char *s, long long idx, BloomValue *out,
                     SjitExec *ex);
/* P4: str.bytes() byte length and str.char() UTF-8 character (same rules as
   vm.c OP_STR_BYTES / OP_STR_CHAR; range error "str.char() index out of
   range").  sjit_rt_str_char writes an owned VAL_STR into *out on success. */
long long sjit_rt_str_bytes(const char *s);
int  sjit_rt_str_char(const char *s, long long idx, BloomValue *out,
                      SjitExec *ex);
int  sjit_rt_list_write(BloomValue *lst, long long idx, long long type,
                        unsigned long long payload, SjitExec *ex);
int  sjit_rt_list_push(BloomValue *lst, long long type, unsigned long long payload,
                       SjitExec *ex);
int  sjit_rt_list_pop(BloomValue *lst, BloomValue *out, SjitExec *ex);
int  sjit_rt_list_sort(BloomValue *lst, SjitExec *ex);
int  sjit_rt_list_first(const BloomValue *lst, BloomValue *out, SjitExec *ex);
int  sjit_rt_list_last(const BloomValue *lst, BloomValue *out, SjitExec *ex);

/* Map helpers (Stage 4): every mutation/lookup goes through the VM's own
   map_set / map_get / map_has / map_del / val_map_empty primitives, so
   hashing, insertion order and copy-on-write stay the single implementation.
   Error-returning helpers return 0 on success, 1 on error (message in
   ex->err).  Keys and scalar payloads are borrowed; map_set clones. */
void sjit_rt_map_new(BloomValue *dst);
int  sjit_rt_map_set(BloomValue *m, const char *key, long long type,
                     unsigned long long payload, SjitExec *ex);
int  sjit_rt_map_get(const BloomValue *m, const char *key, BloomValue *out,
                     SjitExec *ex);
int  sjit_rt_map_has(const BloomValue *m, const char *key, BloomValue *out,
                     SjitExec *ex);
int  sjit_rt_map_del(BloomValue *m, const char *key, SjitExec *ex);
int  sjit_rt_map_keys(const BloomValue *m, BloomValue *out, SjitExec *ex);
int  sjit_rt_map_vals(const BloomValue *m, BloomValue *out, SjitExec *ex);

/* Small ownership helpers for compiled code. */
void sjit_rt_zero_val(BloomValue *v);                        /* v = none */
void sjit_rt_clone_list(BloomValue *dst, const BloomValue *src); /* list or map */
void sjit_rt_drop_val(BloomValue *v);
/* Stage 5c capture export: replace *dst (which holds the entry snapshot)
   with a clone of the final capture-cell value.  Used by the native
   epilogue on both the normal and the error path. */
void sjit_rt_cap_export_scalar(BloomValue *dst, unsigned long long payload,
                               long long type);
void sjit_rt_cap_export_box(BloomValue *dst, const BloomValue *src);
/* U1b: settle owned cells copied out of a native frame discarded by a
   helper longjmp.  Written capture cells replace their env slot
   (env_slots[cap], dropped first); other capture cells and owned local/temp
   cells release their heap reference.  snaps[] is indexed like ds[]. */
struct SjitSlot;
union SjitSnap;
struct SjitCap;
void sjit_rt_abort_settle(const struct SjitSlot *ds, union SjitSnap *snaps,
                          int count, BloomValue *const *env_slots,
                          const struct SjitCap *caps, int nc);

#endif /* BLOOMX_SJIT_RT_H */
