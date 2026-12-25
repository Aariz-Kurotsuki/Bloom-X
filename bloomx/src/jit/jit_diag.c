/*
 * bloomx/jit/jit_diag.c — decline counters + --profile section (see header).
 */

#include "jit_diag.h"
#include "jit_site.h"
#include "../bx_tls.h"

#include <stdlib.h>
#include <string.h>

#define DECLINE_MAX_SITES 256

typedef struct {
    int           kind;
    int           line;
    int           col;
    unsigned long counts[JIT_DECLINE__COUNT];
} DeclineSite;

/* Thread-local: the decline log is per-thread diagnostics; never freed. */
static BX_TLS DeclineSite g_sites[DECLINE_MAX_SITES];
static BX_TLS int         g_site_count;
static BX_TLS unsigned long g_dropped;
static BX_TLS int         g_suppress;

void jit_decline_set_suppress(int on) { g_suppress = on ? 1 : 0; }

const char *jit_decline_reason_name(JitDeclineReason why) {
    switch (why) {
        case JIT_DECLINE_FASTPATH_OFF: return "fastpath-off";
        case JIT_DECLINE_SHAPE:        return "shape";
        case JIT_DECLINE_CONSTANT:     return "constant-folded";
        case JIT_DECLINE_TABLE_FULL:   return "runner-table-full";
        case JIT_DECLINE_MISSING_VAR:  return "missing-var";
        case JIT_DECLINE_VALUE_TYPE:   return "value-type";
        case JIT_DECLINE_SPEC:         return "spec-declined";
        case JIT_DECLINE_CACHE_FULL:   return "cache-full";
        case JIT_DECLINE_DEOPT:        return "deopt";
        default:                       return "?";
    }
}

void jit_decline_record(int kind, int line, int col, JitDeclineReason why) {
    if (g_suppress) return;
    if (why <= JIT_DECLINE_NONE || why >= JIT_DECLINE__COUNT) return;
    for (int i = 0; i < g_site_count; i++) {
        if (g_sites[i].kind == kind && g_sites[i].line == line &&
            g_sites[i].col == col) {
            g_sites[i].counts[why]++;
            return;
        }
    }
    if (g_site_count >= DECLINE_MAX_SITES) {
        g_dropped++;
        return;
    }
    DeclineSite *s = &g_sites[g_site_count++];
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->line = line;
    s->col = col;
    s->counts[why] = 1;
}

static unsigned long site_total(const DeclineSite *s) {
    unsigned long t = 0;
    for (int r = 0; r < JIT_DECLINE__COUNT; r++) t += s->counts[r];
    return t;
}

static int sort_sites(const void *pa, const void *pb) {
    const DeclineSite *a = &g_sites[*(const int *)pa];
    const DeclineSite *b = &g_sites[*(const int *)pb];
    unsigned long ta = site_total(a), tb = site_total(b);
    if (ta != tb) return ta < tb ? 1 : -1;
    if (a->kind != b->kind) return a->kind - b->kind;
    if (a->line != b->line) return a->line - b->line;
    return a->col - b->col;
}

void jit_decline_report(FILE *out) {
    if (!out) out = stderr;
    if (jit_decline_total() == 0) return;

    int order[DECLINE_MAX_SITES];
    for (int i = 0; i < g_site_count; i++) order[i] = i;
    if (g_site_count > 1)
        qsort(order, (size_t)g_site_count, sizeof(int), sort_sites);

    fprintf(out, "\n  jit declines\n");
    fprintf(out, "  %-5s %-11s %10s  %s\n", "kind", "line:col",
            "declines", "reasons");
    for (int k = 0; k < g_site_count; k++) {
        const DeclineSite *s = &g_sites[order[k]];
        char reasons[192];
        size_t used = 0;
        reasons[0] = '\0';
        for (int r = 1; r < JIT_DECLINE__COUNT; r++) {
            if (!s->counts[r]) continue;
            int n = snprintf(reasons + used, sizeof(reasons) - used,
                             "%s%s x%lu", used ? ", " : "",
                             jit_decline_reason_name((JitDeclineReason)r),
                             s->counts[r]);
            if (n > 0 && used + (size_t)n < sizeof(reasons))
                used += (size_t)n;
        }
        char cell[32];
        snprintf(cell, sizeof(cell), "%d:%d", s->line, s->col);
        fprintf(out, "  %-5s %-11s %10lu  %s\n",
                s->kind == JIT_SITE_LOOP ? "loop" :
                s->kind == JIT_SITE_FUNC ? "func" :
                s->kind == JIT_SITE_BLOCK ? "block" : "expr",
                cell, site_total(s), reasons);
    }
    if (g_dropped)
        fprintf(out, "  (+%lu more site decl records not recorded)\n",
                g_dropped);
    fflush(out);
}

unsigned long jit_decline_total(void) {
    unsigned long t = 0;
    for (int i = 0; i < g_site_count; i++) t += site_total(&g_sites[i]);
    return t + g_dropped;
}

void jit_decline_reset(void) {
    g_site_count = 0;
    g_dropped = 0;
    memset(g_sites, 0, sizeof(g_sites));
}
