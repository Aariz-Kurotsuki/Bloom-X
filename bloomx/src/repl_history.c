/* repl_history.c — REPL command history: slot pool + FIFO order + hash index. */
#include "repl_history.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REPL_HISTORY_DEFAULT_CAP 500
#define REPL_HISTORY_MAX_LINE    4096   /* stored entry length cap */

typedef struct {
    char *line;      /* NULL = free slot */
    unsigned long long hash;
    int   stamp;     /* monotonic insertion stamp for ordering-free lookup */
} HistSlot;

struct ReplHistory {
    HistSlot *slots;
    int  cap;        /* slot pool size */
    int  used;       /* occupied slots */
    int *order;      /* ring of slot ids, logical oldest..newest */
    int  order_head; /* index in order[] of the oldest entry */
    int  count;      /* number of logical entries (<= cap) */
    int *table;      /* open-addressing hash table storing slot id, -1 empty */
    int  table_cap;  /* power of two */
};

static unsigned long long hist_hash(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (unsigned long long)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static int hist_table_find(const ReplHistory *h, const char *line,
                           unsigned long long hv) {
    int mask = h->table_cap - 1;
    int i = (int)(hv & (unsigned long long)mask);
    while (h->table[i] != -1) {
        int s = h->table[i];
        if (h->slots[s].hash == hv && strcmp(h->slots[s].line, line) == 0)
            return i;
        i = (i + 1) & mask;
    }
    return -1;
}

static void hist_table_insert(ReplHistory *h, int slot, unsigned long long hv) {
    int mask = h->table_cap - 1;
    int i = (int)(hv & (unsigned long long)mask);
    while (h->table[i] != -1) i = (i + 1) & mask;
    h->table[i] = slot;
}

/* Backward-shift deletion keeps the table tombstone-free. */
static void hist_table_delete_at(ReplHistory *h, int pos) {
    int mask = h->table_cap - 1;
    int i = pos;
    for (;;) {
        h->table[i] = -1;
        int j = i;
        for (;;) {
            j = (j + 1) & mask;
            if (h->table[j] == -1) return;
            int home = (int)(h->slots[h->table[j]].hash & (unsigned long long)mask);
            /* Move j back to i if its home is not strictly between i and j. */
            int between = (i <= j) ? (home > i && home <= j)
                                   : (home > i || home <= j);
            if (!between) {
                h->table[i] = h->table[j];
                i = j;
                break;
            }
        }
    }
}

static void hist_rehash(ReplHistory *h, int new_cap) {
    free(h->table);
    h->table_cap = new_cap;
    h->table = (int *)malloc((size_t)new_cap * sizeof(int));
    if (!h->table) { h->table_cap = 0; return; }
    for (int i = 0; i < new_cap; i++) h->table[i] = -1;
    for (int i = 0; i < h->count; i++) {
        int s = h->order[(h->order_head + i) % h->cap];
        hist_table_insert(h, s, h->slots[s].hash);
    }
}

ReplHistory *repl_history_new(int cap) {
    if (cap <= 0) cap = REPL_HISTORY_DEFAULT_CAP;
    ReplHistory *h = (ReplHistory *)calloc(1, sizeof(ReplHistory));
    if (!h) return NULL;
    h->cap = cap;
    h->slots = (HistSlot *)calloc((size_t)cap, sizeof(HistSlot));
    h->order = (int *)calloc((size_t)cap, sizeof(int));
    h->table_cap = 64;
    while (h->table_cap < cap * 4) h->table_cap <<= 1;
    h->table = (int *)malloc((size_t)h->table_cap * sizeof(int));
    if (!h->slots || !h->order || !h->table) {
        repl_history_free(h);
        return NULL;
    }
    for (int i = 0; i < h->table_cap; i++) h->table[i] = -1;
    return h;
}

void repl_history_free(ReplHistory *h) {
    if (!h) return;
    if (h->slots) {
        for (int i = 0; i < h->cap; i++) free(h->slots[i].line);
        free(h->slots);
    }
    free(h->order);
    free(h->table);
    free(h);
}

int repl_history_count(const ReplHistory *h) { return h ? h->count : 0; }

const char *repl_history_get(const ReplHistory *h, int index) {
    if (!h || index < 0 || index >= h->count) return NULL;
    int s = h->order[(h->order_head + index) % h->cap];
    return h->slots[s].line;
}

static int hist_all_blank(const char *s) {
    for (; *s; s++)
        if (*s != ' ' && *s != '\t') return 0;
    return 1;
}

void repl_history_add(ReplHistory *h, const char *line) {
    if (!h || !line || !*line || hist_all_blank(line)) return;
    /* Skip a consecutive duplicate (the newest entry is already this line). */
    if (h->count > 0) {
        const char *last = repl_history_get(h, h->count - 1);
        if (last && strcmp(last, line) == 0) return;
    }
    size_t len = strlen(line);
    if (len > REPL_HISTORY_MAX_LINE) return;
    unsigned long long hv = hist_hash(line);

    /* Erase an older identical occurrence (move-to-newest). */
    if (h->table_cap > 0) {
        int ti = hist_table_find(h, line, hv);
        if (ti >= 0) {
            int slot = h->table[ti];
            hist_table_delete_at(h, ti);
            /* Remove slot from the FIFO order list. */
            int pos = -1;
            for (int i = 0; i < h->count; i++) {
                if (h->order[(h->order_head + i) % h->cap] == slot) { pos = i; break; }
            }
            if (pos >= 0) {
                for (int i = pos; i + 1 < h->count; i++)
                    h->order[(h->order_head + i) % h->cap] =
                        h->order[(h->order_head + i + 1) % h->cap];
                h->count--;
            }
            free(h->slots[slot].line);
            h->slots[slot].line = NULL;
            h->used--;
        }
    }

    /* Find a free slot; evict the oldest entry when the pool is full. */
    int slot = -1;
    for (int i = 0; i < h->cap; i++) {
        if (h->slots[i].line == NULL) { slot = i; break; }
    }
    if (slot < 0) {
        slot = h->order[h->order_head];
        h->order_head = (h->order_head + 1) % h->cap;
        h->count--;
        h->used--;
        if (h->table_cap > 0) {
            int ti = hist_table_find(h, h->slots[slot].line, h->slots[slot].hash);
            if (ti >= 0) hist_table_delete_at(h, ti);
        }
        free(h->slots[slot].line);
        h->slots[slot].line = NULL;
    }

    char *copy = (char *)malloc(len + 1);
    if (!copy) return;
    memcpy(copy, line, len + 1);
    h->slots[slot].line = copy;
    h->slots[slot].hash = hv;
    h->slots[slot].stamp = h->count;
    h->used++;
    h->order[(h->order_head + h->count) % h->cap] = slot;
    h->count++;

    if (h->table_cap == 0) hist_rehash(h, 64);
    while (h->table_cap > 0 && h->count * 2 >= h->table_cap)
        hist_rehash(h, h->table_cap * 2);
    if (h->table_cap > 0) hist_table_insert(h, slot, hv);
}

int repl_history_load(ReplHistory *h, const char *path) {
    if (!h || !path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[REPL_HISTORY_MAX_LINE + 3];
    int added = 0;
    while (fgets(buf, (int)sizeof(buf), f)) {
        size_t n = strlen(buf);
        int had_nl = (n > 0 && buf[n - 1] == '\n');
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
        if (n > REPL_HISTORY_MAX_LINE) {
            /* Over-long line: skip it and consume the rest of the line. */
            if (!had_nl) {
                int c;
                while ((c = fgetc(f)) != EOF && c != '\n') { }
            }
            continue;
        }
        if (n == 0) continue;
        repl_history_add(h, buf);
        added++;
    }
    fclose(f);
    return added;
}

int repl_history_save(const ReplHistory *h, const char *path) {
    if (!h || !path || !*path) return 0;
    char tmp[1024];
    if (strlen(path) + 5 >= sizeof(tmp)) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return 0;
    for (int i = 0; i < h->count; i++) {
        const char *line = repl_history_get(h, i);
        if (line) fprintf(f, "%s\n", line);
    }
    if (fclose(f) != 0) { remove(tmp); return 0; }
    if (rename(tmp, path) != 0) { remove(tmp); return 0; }
    return 1;
}
