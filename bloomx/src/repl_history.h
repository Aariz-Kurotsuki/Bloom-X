/* repl_history.h — REPL command history (custom slot pool + hash index).
 *
 * Data structure (our own, no external library):
 *   - a fixed-capacity pool of string slots (the newest `cap` entries),
 *   - a FIFO order list of slot ids (oldest .. newest) for arrow navigation,
 *   - an open-addressing hash table (FNV-1a 64-bit) from line -> slot, so
 *     "erase old duplicates" is O(1) average instead of a linear scan.
 *
 * Policy: blank lines are ignored; adding a line that already exists in the
 * history erases the old occurrence and re-appends the line as the newest
 * entry (readline's HISTCONTROL=erasedups); otherwise the oldest entry is
 * evicted when the pool is full.
 */
#ifndef BLOOMX_REPL_HISTORY_H
#define BLOOMX_REPL_HISTORY_H

typedef struct ReplHistory ReplHistory;

ReplHistory *repl_history_new(int cap);
void repl_history_free(ReplHistory *h);
void repl_history_add(ReplHistory *h, const char *line);
int repl_history_count(const ReplHistory *h);
/* 0 = oldest, count-1 = newest; NULL when index is out of range. */
const char *repl_history_get(const ReplHistory *h, int index);

/* Load lines from path (one entry per line, CR stripped, max entry length
   capped, blank lines ignored). Returns number of entries added. */
int repl_history_load(ReplHistory *h, const char *path);
/* Save all entries to path (atomically via temp file + rename). Returns 1
   on success. */
int repl_history_save(const ReplHistory *h, const char *path);

#endif
