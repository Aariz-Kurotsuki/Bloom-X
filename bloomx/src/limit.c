/* bloomx/limit.c — watchdog thread and fork safety for the P1 time limit.
 *
 * Registry: fixed-size static array (no malloc anywhere in a fork handler).
 * A recursively-safe design is not needed here: arm/disarm/scan only ever
 * hold the mutex for a few instructions and never call back into a limited
 * script.  The watchdog thread is started lazily on the first bx_limit_arm()
 * of the process (unlimited instances never start it).
 *
 * Fork safety (docs/archive/embedding/SANDBOX_LIMITS_PROPOSAL.md §11):
 *   - a constructor registers pthread_atfork(wd_prepare, wd_parent, wd_child);
 *   - prepare locks the registry mutex, parent unlocks;
 *   - child re-initialises mutex/condvar by plain assignment, clears the
 *     registry, marks the watchdog not started, records its own pid, and sets
 *     stop=1 on every call that was active on the forking thread (the child
 *     has no watchdog; the call aborts at its next checkpoint instead of
 *     running unbounded);
 *   - arm/disarm check g_owner_pid == getpid() and rebuild the state on a
 *     mismatch, so a raw fork that bypassed pthread_atfork is covered on the
 *     next BloomX call; bloomx_after_fork() does the same explicitly.
 */
#include "limit.h"

#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define BX_LIMIT_MAX_ACTIVE 256

typedef struct {
    volatile unsigned char *stop;
    uint64_t  deadline_ns;    /* CLOCK_MONOTONIC ns; 0 = already fired */
    pthread_t owner;
    int       in_use;
} BxLimitReg;

static BxLimitReg g_reg[BX_LIMIT_MAX_ACTIVE];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
/* Static-initialiser copies: the child handler assigns these over the live
   objects (plain memory writes, no pthread_* calls after fork). */
static const pthread_mutex_t bx_mu_static = PTHREAD_MUTEX_INITIALIZER;
static const pthread_cond_t  bx_cv_static = PTHREAD_COND_INITIALIZER;

static int   g_wd_started;      /* watchdog thread exists in g_owner_pid */
static pid_t g_owner_pid;       /* pid that owns the state above         */
static int   g_atfork_registered;
static unsigned long g_fired;   /* flags set by the watchdog (diagnostics) */

uint64_t bx_limit_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#define bx_mono_ns bx_limit_mono_ns

uint64_t bx_limit_remaining_ns(void) {
    if (!g_bx_limit_flag) return BX_LIMIT_NO_DEADLINE;
    const BxLimitBlock *b = (const BxLimitBlock *)(uintptr_t)g_bx_limit_flag;
    if (__atomic_load_n(&b->stop, __ATOMIC_ACQUIRE)) return 0;
    uint64_t dl = b->deadline_ns;
    if (dl == 0) return BX_LIMIT_NO_DEADLINE;
    uint64_t now = bx_limit_mono_ns();
    return dl > now ? dl - now : 0;
}

/* Rebuild the registry state in a freshly forked child (single-threaded).
   Plain assignments only: no destroy, no lock, no malloc. */
static void bx_child_reset(void) {
    g_mu = bx_mu_static;
    g_cv = bx_cv_static;
    for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++) {
        g_reg[i].stop = NULL;
        g_reg[i].deadline_ns = 0;
        g_reg[i].in_use = 0;
    }
    g_wd_started = 0;
    g_owner_pid = getpid();
}

static void bx_atfork_prepare(void) { pthread_mutex_lock(&g_mu); }
static void bx_atfork_parent(void)  { pthread_mutex_unlock(&g_mu); }

static void bx_atfork_child(void) {
    pthread_t me = pthread_self();
    for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++) {
        if (g_reg[i].in_use && g_reg[i].stop &&
            pthread_equal(g_reg[i].owner, me))
            __atomic_store_n(g_reg[i].stop, 1, __ATOMIC_RELEASE);
    }
    bx_child_reset();
}

__attribute__((constructor))
static void bx_limit_ctor(void) {
    if (g_owner_pid == 0) g_owner_pid = getpid();
    if (!g_atfork_registered) {
        if (pthread_atfork(bx_atfork_prepare, bx_atfork_parent,
                           bx_atfork_child) == 0)
            g_atfork_registered = 1;
    }
}

/* Caller holds g_mu.  Sets stop=1 for every armed entry whose deadline has
   passed and clears its deadline (it stays in_use until disarm). */
static void bx_wd_fire_locked(uint64_t now) {
    for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++) {
        BxLimitReg *r = &g_reg[i];
        if (!r->in_use || r->deadline_ns == 0) continue;
        if (r->deadline_ns <= now) {
            if (r->stop) __atomic_store_n(r->stop, 1, __ATOMIC_RELEASE);
            r->deadline_ns = 0;
            g_fired++;
        }
    }
}

static void *bx_watchdog_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        uint64_t now = bx_mono_ns();
        bx_wd_fire_locked(now);
        uint64_t next = 0;
        for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++) {
            BxLimitReg *r = &g_reg[i];
            if (r->in_use && r->deadline_ns != 0 &&
                (next == 0 || r->deadline_ns < next))
                next = r->deadline_ns;
        }
        if (next == 0) {
            pthread_cond_wait(&g_cv, &g_mu);
        } else {
            uint64_t wait_ns = next > now ? next - now : 0;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += (time_t)(wait_ns / 1000000000ULL);
            ts.tv_nsec += (long)(wait_ns % 1000000000ULL);
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&g_cv, &g_mu, &ts);
        }
    }
    return NULL;
}

void bx_limit_arm(BxLimitBlock *b) {
    if (!b || !b->has_limit || b->time_ms == 0) return;
    if (g_owner_pid != getpid()) bx_child_reset();   /* raw fork: rebuild */
    /* D20: saturate instead of wrapping.  The time between bloomx_set_limits
       and this arm can make a budget that fit at set time overflow now; a
       wrapped deadline would fire immediately. */
    uint64_t now0 = bx_mono_ns();
    uint64_t add  = b->time_ms * 1000000ULL;   /* set_limits keeps this <= UINT64_MAX */
    uint64_t dl   = (add > UINT64_MAX - now0) ? UINT64_MAX : now0 + add;
    __atomic_store_n(&b->stop, 0, __ATOMIC_RELEASE);
    b->deadline_ns = dl;

    pthread_mutex_lock(&g_mu);
    if (!g_wd_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, bx_watchdog_main, NULL) == 0) {
            pthread_detach(t);
            g_wd_started = 1;
        } else {
            /* No watchdog possible: fail safe — the call aborts at its first
               checkpoint instead of running without any budget. */
            __atomic_store_n(&b->stop, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_mu);
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++)
        if (!g_reg[i].in_use) { slot = i; break; }
    if (slot < 0) {
        /* Registry full (pathological nesting): fail safe as above. */
        __atomic_store_n(&b->stop, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_mu);
        return;
    }
    g_reg[slot].stop = &b->stop;
    g_reg[slot].deadline_ns = dl;
    g_reg[slot].owner = pthread_self();
    g_reg[slot].in_use = 1;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

void bx_limit_disarm(BxLimitBlock *b) {
    if (!b) return;
    if (g_owner_pid == getpid()) {
        pthread_mutex_lock(&g_mu);
        for (int i = 0; i < BX_LIMIT_MAX_ACTIVE; i++) {
            if (g_reg[i].in_use && g_reg[i].stop == &b->stop) {
                g_reg[i].in_use = 0;
                g_reg[i].stop = NULL;
                g_reg[i].deadline_ns = 0;
                break;
            }
        }
        pthread_mutex_unlock(&g_mu);
    }
    __atomic_store_n(&b->stop, 0, __ATOMIC_RELEASE);
    b->deadline_ns = 0;
}

void bx_limit_after_fork(void) {
    /* Idempotent: only rebuilds when the pid changed (a fork bypassed
       pthread_atfork, e.g. a raw syscall). */
    if (g_owner_pid != getpid()) bx_child_reset();
}
