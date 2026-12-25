/* bloomx/tls_cleanup.c - see tls_cleanup.h. */
#include "tls_cleanup.h"

#if defined(_MSC_VER) || !defined(__unix__) && !defined(__APPLE__)
/* Non-POSIX build: no pthread-key destructor; threads live for the process. */
void bx_immortal_add(void *base) { (void)base; }
int  bx_thread_state_register(void) { return 0; }
#else

#include <pthread.h>
#include <stdlib.h>

/* ── Immortal allocations: process-lifetime, reachable from a global root ── */

typedef struct BxImmortalNode {
    void                 *base;
    struct BxImmortalNode *next;
} BxImmortalNode;

static pthread_mutex_t  g_immortal_mu   = PTHREAD_MUTEX_INITIALIZER;
static BxImmortalNode  *g_immortal_head = NULL;

void bx_immortal_add(void *base) {
    if (!base) return;
    /* Plain malloc: never fails the BloomX allocation cap and never calls
       back into the VM/interning code. */
    BxImmortalNode *n = (BxImmortalNode *)malloc(sizeof *n);
    if (!n) return;                      /* allocation stays unfreed */
    n->base = base;
    pthread_mutex_lock(&g_immortal_mu);
    n->next = g_immortal_head;
    g_immortal_head = n;
    pthread_mutex_unlock(&g_immortal_mu);
}

/* ── Thread-exit cleanup ─────────────────────────────────────────────────── */

static void bx_tls_destructor(void *unused) {
    (void)unused;
    bx_vm_thread_cleanup();
    bx_ffi_thread_cleanup();
    bx_intern_thread_cleanup();
    bx_value_thread_cleanup();
}

static pthread_key_t  g_tls_key;
static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;
static int            g_tls_key_ok = 0;

static void tls_key_init(void) {
    g_tls_key_ok = (pthread_key_create(&g_tls_key, bx_tls_destructor) == 0);
}

int bx_thread_state_register(void) {
    pthread_once(&g_tls_once, tls_key_init);
    if (!g_tls_key_ok) return -1;
    if (pthread_setspecific(g_tls_key, (void *)1) != 0) return -1;
    return 0;
}

#endif /* POSIX */
