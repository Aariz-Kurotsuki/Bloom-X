/*
 * bloomx/net.c — TCP sockets with the BloomX framed packet layer.
 *
 * Layering (see net.h and LANGUAGE.md "net.*"):
 *   raw TCP fd  ->  framed packets  ->  BloomX handles (ints 1..256)
 *
 * Every byte that arrives from the network is attacker-reachable input and is
 * treated like json.c treats JSON text: parsed by pure functions
 * (bx_net_header_parse / bx_net_frame_parse) that validate the type byte and
 * the 4-byte length against BX_NET_MAX_PAYLOAD (65536) BEFORE any allocation,
 * and that never longjmp.  Protocol failures bubble up as a message in `err`;
 * the VM handler turns that into a catchable error_runtime().
 *
 * Wire format (big-endian):
 *   [type:1][tag:4][next_tag:4][length:4][payload:length]
 *   - tag       sequence id of this packet (sender starts at 1, +1 per packet,
 *               never reused; retransmissions repeat the same frame)
 *   - next_tag  hint: tag the sender will use for its next packet.  The first
 *               packet of a connection is accepted unconditionally; from the
 *               second packet on the receiver compares tag with the expected
 *               value.  tag < expected = duplicate (re-ACK, do not re-apply);
 *               tag > expected = gap (report TAG_GAP once, wait for resend).
 *   - length    payload size; hard-capped at 65536 (BX_NET_MAX_PAYLOAD).
 *
 * Chunk-size negotiation:
 *   standard sizes 512, 1024, 4096, 16384, 65536; 512 is the mandatory floor.
 *   Normal CONNECT carries the client's list; the SERVER finalizes and picks
 *   the largest common size, replying CONNECT_OK with it.  FORCE CONNECT
 *   carries one size; the server accepts it verbatim or replies ERROR
 *   (SIZE_MISMATCH) and refuses.  Neither path can exceed 65536.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "net.h"
#include "vm.h"      /* g_bx_cur_ctx: per-instance socket table */
#include "limit.h"    /* g_bx_limit_flag: stop byte of the entered instance (N2/N1) */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

/* ════════════════════════════════════════════════════════════════════════════
 * Pure helpers: byte order, framing, negotiation.  No OS calls, no longjmp,
 * safe to feed arbitrary bytes (tools/fuzz_net.c links only this half).
 * ════════════════════════════════════════════════════════════════════════════ */

static void put32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}
static uint32_t get32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint16_t get16(const unsigned char *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static void put16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}
static void put64(unsigned char *p, uint64_t v) {
    put32(p, (uint32_t)(v >> 32));
    put32(p + 4, (uint32_t)v);
}
static uint64_t get64(const unsigned char *p) {
    return ((uint64_t)get32(p) << 32) | (uint64_t)get32(p + 4);
}

/* ── Package ACK payload parsers (pure; shared with tools/fuzz_net.c) ───── */

int bx_net_parse_package(const unsigned char *pl, uint32_t len,
                         uint32_t *tid, uint32_t *pid,
                         const unsigned char **data, uint32_t *dlen) {
    if (!pl || len < BX_NET_PKG_HDR || pl[0] != 'P') return 0;
    if (tid) *tid = get32(pl + 1);
    if (pid) *pid = get32(pl + 5);
    if (data) *data = pl + BX_NET_PKG_HDR;
    if (dlen) *dlen = len - BX_NET_PKG_HDR;
    return 1;
}

int bx_net_parse_list_part(const unsigned char *pl, uint32_t len,
                           uint32_t *tid, uint32_t *part, uint32_t *parts,
                           uint32_t *total, uint32_t *count) {
    if (!pl || len < BX_NET_PL_HDR || pl[0] != 'L') return 0;
    uint32_t t = get32(pl + 1);
    uint32_t p = get16(pl + 5);
    uint32_t ps = get16(pl + 7);
    uint32_t tot = get32(pl + 9);
    uint32_t cnt = get16(pl + 13);
    if (ps < 1 || p >= ps) return 0;
    if ((size_t)len != (size_t)BX_NET_PL_HDR + (size_t)cnt * 4u) return 0;
    if (cnt > BX_NET_PL_MAX_IDS || tot > BX_NET_MAX_PKGS) return 0;
    if ((tot == 0) != (cnt == 0)) return 0;
    if (tid) *tid = t;
    if (part) *part = p;
    if (parts) *parts = ps;
    if (total) *total = tot;
    if (count) *count = cnt;
    return 1;
}

int bx_net_parse_missing_list(const unsigned char *pl, uint32_t len,
                              uint32_t *tid, uint32_t *part, uint32_t *parts,
                              uint32_t *count) {
    if (!pl || len < BX_NET_ML_HDR || pl[0] != 'M') return 0;
    uint32_t t = get32(pl + 1);
    uint32_t p = get16(pl + 5);
    uint32_t ps = get16(pl + 7);
    uint32_t cnt = get16(pl + 9);
    if (ps < 1 || p >= ps) return 0;
    if ((size_t)len != (size_t)BX_NET_ML_HDR + (size_t)cnt * 4u) return 0;
    if (cnt > BX_NET_ML_MAX_IDS) return 0;
    if (tid) *tid = t;
    if (part) *part = p;
    if (parts) *parts = ps;
    if (count) *count = cnt;
    return 1;
}

int bx_net_parse_done(const unsigned char *pl, uint32_t len,
                      uint32_t *flags, uint32_t *tid, uint32_t *total) {
    if (!pl || len != 9u) return 0;
    if ((pl[0] & ~1u) != 0) return 0;      /* only bit 0 (SINGLE) is defined */
    if (flags) *flags = pl[0];
    if (tid) *tid = get32(pl + 1);
    if (total) *total = get32(pl + 5);
    return 1;
}

int bx_net_parse_xfer_ok(const unsigned char *pl, uint32_t len,
                         uint32_t *tid, uint32_t *total) {
    if (!pl || len != 8u) return 0;
    if (tid) *tid = get32(pl);
    if (total) *total = get32(pl + 4);
    return 1;
}

const char *bx_net_type_name(unsigned type) {
    switch (type) {
        case BX_NET_CONNECT:       return "CONNECT";
        case BX_NET_CONNECT_OK:    return "CONNECT_OK";
        case BX_NET_PING:          return "PING";
        case BX_NET_PONG:          return "PONG";
        case BX_NET_DATA:          return "DATA";
        case BX_NET_DATA_ACK:      return "DATA_ACK";
        case BX_NET_FILE_START:    return "FILE_START";
        case BX_NET_FILE_START_OK: return "FILE_START_OK";
        case BX_NET_FILE_END:      return "FILE_END";
        case BX_NET_FILE_END_OK:   return "FILE_END_OK";
        case BX_NET_DISCONNECT:    return "DISCONNECT";
        case BX_NET_DISCONNECT_OK: return "DISCONNECT_OK";
        case BX_NET_ERROR:         return "ERROR";
        case BX_NET_PACKAGE:       return "PACKAGE";
        case BX_NET_PACKAGE_LIST:  return "PACKAGE_LIST";
        case BX_NET_MISSING_LIST:  return "MISSING_LIST";
        case BX_NET_DONE:          return "DONE";
        case BX_NET_TRANSFER_OK:   return "TRANSFER_OK";
        case BX_NET_PKG_ACK:       return "PKG_ACK";
        default:                   return "UNKNOWN";
    }
}

static const char *net_reason_name(uint32_t code) {
    switch (code) {
        case BX_NET_ERR_SIZE_MISMATCH: return "SIZE_MISMATCH";
        case BX_NET_ERR_TIMEOUT_FORCED_DISCONNECT: return "TIMEOUT_FORCED_DISCONNECT";
        case BX_NET_ERR_CAPACITY_MISMATCH: return "CAPACITY_MISMATCH";
        case BX_NET_ERR_TAG_GAP: return "TAG_GAP";
        case BX_NET_ERR_PROTOCOL: return "PROTOCOL";
        case BX_NET_ERR_UNKNOWN_TRANSFER: return "UNKNOWN_TRANSFER";
        case BX_NET_ERR_UNKNOWN_PACKAGE: return "UNKNOWN_PACKAGE";
        case BX_NET_ERR_LIST_INVALID: return "LIST_INVALID";
        case BX_NET_ERR_TRANSFER_TOO_LARGE: return "TRANSFER_TOO_LARGE";
        default: return "UNKNOWN";
    }
}

size_t bx_net_header_write(unsigned char *out, unsigned type, uint32_t tag,
                           uint32_t next_tag, uint32_t length) {
    out[0] = (unsigned char)type;
    put32(out + 1, tag);
    put32(out + 5, next_tag);
    put32(out + 9, length);
    return BX_NET_HEADER_BYTES;
}

int bx_net_header_parse(const unsigned char *buf, size_t len, BxFrame *out,
                        char *err, size_t err_cap) {
    if (!buf || !out) return 0;
    if (len < BX_NET_HEADER_BYTES) {
        if (err && err_cap)
            snprintf(err, err_cap, "packet header too short (%u of %u bytes)",
                     (unsigned)len, (unsigned)BX_NET_HEADER_BYTES);
        return 0;
    }
    out->type = buf[0];
    out->tag = get32(buf + 1);
    out->next_tag = get32(buf + 5);
    out->length = get32(buf + 9);
    out->payload = NULL;
    if (out->type < 1 || out->type > BX_NET_TYPE_MAX) {
        if (err && err_cap)
            snprintf(err, err_cap, "unknown packet type %u", out->type);
        return 0;
    }
    /* THE single most important safety rule: a length field is never trusted
       past the hard ceiling, whichever code path (negotiation, FORCE, or a
       hostile peer) produced it. */
    if (out->length > BX_NET_MAX_PAYLOAD) {
        if (err && err_cap)
            snprintf(err, err_cap,
                     "packet length %lu exceeds hard ceiling %u",
                     (unsigned long)out->length, (unsigned)BX_NET_MAX_PAYLOAD);
        return 0;
    }
    return 1;
}

int bx_net_frame_parse(const unsigned char *buf, size_t len, BxFrame *out,
                       char *err, size_t err_cap) {
    if (!bx_net_header_parse(buf, len, out, err, err_cap)) return 0;
    if (len < (size_t)BX_NET_HEADER_BYTES + (size_t)out->length) {
        if (err && err_cap)
            snprintf(err, err_cap, "truncated packet body (need %lu bytes, have %lu)",
                     (unsigned long)out->length,
                     (unsigned long)(len - BX_NET_HEADER_BYTES));
        return 0;
    }
    out->payload = buf + BX_NET_HEADER_BYTES;
    return 1;
}

/* Standard chunk sizes every BloomX build supports.  512 is the mandatory
   floor; 65536 equals the hard ceiling. */
static const uint32_t k_std_sizes[] = { 512u, 1024u, 4096u, 16384u, 65536u };
static const int k_std_count = (int)(sizeof(k_std_sizes) / sizeof(k_std_sizes[0]));

static int net_is_standard_size(uint32_t v) {
    for (int i = 0; i < k_std_count; i++)
        if (k_std_sizes[i] == v) return 1;
    return 0;
}

int bx_net_negotiate(const uint32_t *a, int na, const uint32_t *b, int nb,
                     uint32_t *out) {
    uint32_t best = 0;
    if (!a || !b || !out) return 0;
    for (int i = 0; i < na; i++) {
        if (!net_is_standard_size(a[i])) continue; /* only standard sizes */
        for (int j = 0; j < nb; j++) {
            if (a[i] == b[j] && a[i] > best) best = a[i];
        }
    }
    if (best == 0) return 0;
    *out = best;
    return 1;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Platform layer
 * ════════════════════════════════════════════════════════════════════════════ */

#ifndef __linux__

/* Non-Linux builds: every network operation fails with a clear message. */
static int net_unsupported(char *err, size_t cap) {
    if (err && cap)
        snprintf(err, cap, "networking is not supported on this platform (Linux/POSIX only)");
    return 0;
}
int bx_net_open_tcp(int *out, char *err, size_t cap) { (void)out; return net_unsupported(err, cap); }
int bx_net_bind(int s, const char *h, int p, char *e, size_t c) { (void)s;(void)h;(void)p; return net_unsupported(e, c); }
int bx_net_listen(int s, int b, char *e, size_t c) { (void)s;(void)b; return net_unsupported(e, c); }
int bx_net_local_port(int s) { (void)s; return -1; }
int bx_net_accept(int s, int *o, char *e, size_t c) { (void)s;(void)o; return net_unsupported(e, c); }
int bx_net_connect(const char *h, int p, int f, int *o, char *e, size_t c) { (void)h;(void)p;(void)f;(void)o; return net_unsupported(e, c); }
int bx_net_send(int s, const char *d, size_t l, size_t *q, char *e, size_t c) { (void)s;(void)d;(void)l;(void)q; return net_unsupported(e, c); }
int bx_net_flush(int s, char *e, size_t c) { (void)s; return net_unsupported(e, c); }
int bx_net_recv(int s, size_t m, char **o, size_t *ol, int *eof, int *to, char *e, size_t c) { (void)s;(void)m;(void)o;(void)ol;(void)eof;(void)to; return net_unsupported(e, c); }
int bx_net_send_file(int s, const char *p, unsigned long long *b, char *e, size_t c) { (void)s;(void)p;(void)b; return net_unsupported(e, c); }
int bx_net_recv_file(int s, const char *p, char *n, size_t nc, unsigned long long *b, char *e, size_t c) { (void)s;(void)p;(void)n;(void)nc;(void)b; return net_unsupported(e, c); }
int bx_net_close(int s, char *e, size_t c) { (void)s; return net_unsupported(e, c); }
int bx_net_settimeout(int s, double t, char *e, size_t c) { (void)s;(void)t; return net_unsupported(e, c); }
int bx_net_setheartbeat(int s, double t, char *e, size_t c) { (void)s;(void)t; return net_unsupported(e, c); }
void bx_net_test_drop(int s, int n) { (void)s;(void)n; }
void bx_net_test_dup(int s, int n) { (void)s;(void)n; }
void bx_net_test_legacy(int s, int on) { (void)s;(void)on; }
int  bx_net_test_fd(int s) { (void)s; return -1; }
int  bx_net_test_raw(int s, unsigned t, uint32_t a, uint32_t b, uint32_t l, const void *p, size_t n) { (void)s;(void)t;(void)a;(void)b;(void)l;(void)p;(void)n; return 0; }
void bx_net_shutdown_all(void) { }
void bx_net_table_free(void *table) { (void)table; }
uint32_t bx_net_chunk(int s) { (void)s; return 0; }

#else /* __linux__ */

#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>

enum {
    ST_FREE = 0,
    ST_MASTER,
    ST_BOUND,
    ST_LISTENING,
    ST_CONNECTING,
    ST_CONNECTED,
    ST_EOF
};

typedef struct {
    uint32_t tag;
    unsigned type;
    uint32_t len;
    unsigned char *data;
} NetPending;

/* One retained outbound package (index == package id).  `data` points at the
   user bytes inside a buffer with BX_NET_PKG_FRAME_HEAD bytes of headroom, so
   the frame header + package header can be filled in place and the package
   sent with a single write (no extra copies). */
#define BX_NET_PKG_FRAME_HEAD (BX_NET_HEADER_BYTES + BX_NET_PKG_HDR)
typedef struct {
    unsigned char *data;
    uint32_t len;
} OutPkg;

typedef struct {
    int active;
    uint32_t tid;
    OutPkg *pkgs;
    uint32_t count, cap;
    uint64_t bytes;
    int is_file;            /* body is a send_file transfer */
    uint64_t file_bytes;
    int done_sent;          /* DONE / FILE_END + list already on the wire */
} OutXfer;

/* One received package slot (index == package id). */
typedef struct {
    unsigned char *data;
    uint32_t len;
    unsigned char present;
} InPkg;

typedef struct {
    int active;
    uint32_t tid;
    int is_file;
    InPkg *pkgs;
    uint32_t cap;           /* allocated slots */
    uint32_t total;         /* packages announced by DONE/list (0 = unknown) */
    int have_total;
    uint32_t nrecv;         /* distinct packages stored */
    uint32_t next_deliver;  /* next package id to hand to the application */
    uint64_t bytes;         /* bytes stored */
    int list_done;          /* all PACKAGE_LIST parts seen and valid */
    uint32_t list_parts, list_parts_seen;
    unsigned char *list_part_seen;
    uint32_t list_total;
    uint32_t listed_count;
    unsigned char *listed_map; /* one byte per package id: seen in the list */
    int recovering;         /* MISSING_LIST sent; per-package ACKs active */
    int in_file_part;       /* file_mode hint while packages arrive */
    int file_done;          /* FILE_END seen in this transfer */
    uint64_t file_end_bytes;
    int file_completed;     /* set when FILE_END_OK was sent */
} InXfer;

typedef struct {
    int state;
    int fd;
    double timeout;        /* seconds; 0 = non-blocking */
    double heartbeat;      /* seconds; 0 = disabled */
    uint32_t chunk;        /* negotiated / forced chunk size (0 = unset) */
    uint32_t send_tag;     /* next tag we will use */
    uint32_t recv_expected;/* next_tag promised by the last accepted packet */
    int recv_started;      /* first packet accepted unconditionally */
    int gap_sent;          /* TAG_GAP already reported for the current gap */
    unsigned char *rx_frame; /* frame stash: header + payload of the current frame, plus any bytes of the next frame that came along in the same recv() (allocated lazily) */
    size_t rx_stash;       /* valid bytes in rx_frame starting at the current frame */
    size_t rx_consumed;    /* bytes of rx_frame belonging to the frame already handed out */
    unsigned char *rxbuf;  /* unread user bytes for net.recv */
    size_t rxlen, rxcap;
    size_t rxoff;          /* read offset of the unread bytes in rxbuf */
    NetPending *pending;   /* unacknowledged frames, in send order */
    int pending_count, pending_cap;
    size_t pending_bytes;
    int retries;           /* heartbeat / data resend retries (reset on progress) */
    int ping_outstanding;
    uint32_t ping_tag;
    double ping_sent_at;
    double last_tx, last_rx; /* last successful frame write / accepted frame */
    /* file transfer hand-off from pump_once to recv_file */
    unsigned uf_type;
    uint32_t uf_len;
    unsigned char uf[4096];
    /* last completed/announced file (for duplicate FILE_* replies) */
    int file_active;
    int file_announced;
    FILE *file_fp;
    unsigned long long file_expected;
    unsigned long long file_total;
    unsigned long long file_end_announced;
    int file_end_seen;      /* FILE_END captured for the current file transfer */
    /* Package ACK layer */
    int legacy;             /* 1 = per-frame DATA/DATA_ACK compatibility mode */
    OutXfer out;
    InXfer in;
    uint32_t out_tid_next;  /* next outgoing transfer id (starts at 1) */
    int in_last_valid;      /* tombstone for the last completed inbound transfer */
    uint32_t in_last_tid;
    uint32_t in_last_total;
    int in_last_file;
    uint64_t in_last_bytes;
    int in_expect_file;     /* FILE_START seen; next inbound transfer is a file */
    int in_file_completed;  /* recv_file: current file just completed */
    int uf_pending;         /* recv_file: s->uf holds an unconsumed FILE_* packet */
    /* test hooks */
    int test_drop;
    int test_dup;
    int peer_eof;
} BxNetSock;

/* Socket handles are per instance: when an embedded instance is entered its
   socket table is g_bx_cur_ctx->net_socks (lazily allocated on first use);
   the CLI has no entered context and uses the static default table.  Two
   threads on two instances therefore have two unrelated handle spaces. */
static BxNetSock g_socks_default[BX_NET_MAX_HANDLES];

static BxNetSock *net_table(void) {
    if (g_bx_cur_ctx) {
        if (!g_bx_cur_ctx->net_socks)
            g_bx_cur_ctx->net_socks = bx_calloc(BX_NET_MAX_HANDLES, sizeof(BxNetSock));
        return (BxNetSock *)g_bx_cur_ctx->net_socks;
    }
    return g_socks_default;
}

static void set_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double sock_timeout(const BxNetSock *s) {
    return s->timeout > 0.0 ? s->timeout : 0.0;
}

/* N2: the entered instance's time-budget stop byte is set (watchdog fired).
   Checked between blocking slices so an over-budget call returns quickly; the
   VM's post-call limit_check() then raises E901.  One TLS pointer test when
   no limit is active (CLI / unlimited instances). */
static int net_stopped(void) {
    return g_bx_limit_flag != NULL &&
           __atomic_load_n(g_bx_limit_flag, __ATOMIC_RELAXED) != 0;
}

/* N2: absolute deadline and per-wait slice for a bounded retry loop.  The
   whole loop may run for at most (BX_NET_MAX_RETRIES + 1) socket timeouts,
   even if the peer keeps sending unrelated frames that would otherwise reset
   the per-pump timeout.  A zero timeout (non-blocking socket) keeps the old
   "immediate" slice and relies on the retry counter alone. */
static double net_loop_abs_deadline(double tmo) {
    return tmo > 0.0 ? now_s() + (double)(BX_NET_MAX_RETRIES + 1) * tmo : 0.0;
}
static double net_loop_slice(double now, double tmo, double abs_dl) {
    double slice = tmo > 0.0 ? now + tmo : now;
    return (abs_dl > 0.0 && abs_dl < slice) ? abs_dl : slice;
}

/* handle (1..N) -> slot, or NULL for invalid/free handles */
static BxNetSock *sock_at(int h) {
    if (h < 1 || h > BX_NET_MAX_HANDLES) return NULL;
    BxNetSock *t = net_table();
    if (!t) return NULL;
    BxNetSock *s = &t[h - 1];
    return s->state == ST_FREE ? NULL : s;
}

static int handle_of(const BxNetSock *s) {
    BxNetSock *t = net_table();
    return t ? (int)(s - t) + 1 : 0;
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* N1: clamp a wait to the entered instance's remaining time budget.  Returns
   `want` unchanged when no time limit is active (CLI / unlimited instance). */
static double net_wait_cap(double want) {
    uint64_t rem = bx_limit_remaining_ns();
    if (rem == BX_LIMIT_NO_DEADLINE) return want;
    double left = (double)rem / 1e9;
    return left < want ? left : want;
}

/* poll wrapper: 1 ready, 0 timeout (or stopped / budget used up), -1 error.
   N1: every wait is split into <=100 ms slices and each slice is clamped to
   the entered instance's remaining time budget, so the stop byte and the
   deadline are observed promptly even inside a long socket timeout. */
static int wait_fd(int fd, short events, double timeout_s) {
    struct pollfd p;
    p.fd = fd;
    p.events = events;
    p.revents = 0;
    if (!(timeout_s > 0.0)) timeout_s = 0.0;
    double end = now_s() + timeout_s;
    for (;;) {
        if (net_stopped()) return 0;
        double remain = end - now_s();
        if (remain < 0.0) remain = 0.0;
        double slice = remain < 0.1 ? remain : 0.1;
        slice = net_wait_cap(slice);
        int ms = (int)(slice * 1000.0);
        if (slice > 0.0 && ms == 0) ms = 1;
        int r = poll(&p, 1, ms);
        if (r < 0 && errno == EINTR) continue;
        if (r > 0) return 1;
        if (r < 0) return -1;
        if (net_stopped()) return 0;
        if (net_wait_cap(1.0) <= 0.0) return 0;   /* time budget used up */
        if (now_s() >= end) return 0;             /* overall timeout */
    }
}

/* Read at least min and at most max bytes before deadline in as few recv()
   calls as possible.  The fd is non-blocking, so we attempt the recv first and
   only poll when it actually returns EAGAIN: most reads find data already in
   the kernel buffer and never need a poll() at all. */
static int read_into(int fd, unsigned char *buf, size_t min, size_t max,
                     double deadline, int *timedout, int *eof, size_t *gotp) {
    size_t got = 0;
    *gotp = 0;
    while (got < min) {
        ssize_t r = recv(fd, buf + got, max - got, 0);
        if (r == 0) { *eof = 1; *gotp = got; return -1; }
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                double remain = deadline - now_s();
                if (remain <= 0.0) { *timedout = 1; *gotp = got; return 0; }
                int w = wait_fd(fd, POLLIN, remain);
                if (w == 0) { *timedout = 1; *gotp = got; return 0; }
                if (w < 0) { *gotp = got; return -1; }
                continue;
            }
            *gotp = got;
            return -1;
        }
        got += (size_t)r;
        if (got >= min) break;      /* stop at the first recv that satisfies us */
    }
    *gotp = got;
    return 1;
}

/* Write all n bytes before deadline.  1 ok, 0 timeout, -1 error.
   Attempts send() first and only polls for POLLOUT when it would block. */
static int write_all(int fd, const void *buf, size_t n, double deadline,
                     int *timedout, int *err_no) {
    size_t sent = 0;
    const unsigned char *p = (const unsigned char *)buf;
    while (sent < n) {
        ssize_t r = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                double remain = deadline - now_s();
                if (remain <= 0.0) { *timedout = 1; return 0; }
                int w = wait_fd(fd, POLLOUT, remain);
                if (w == 0) { *timedout = 1; return 0; }
                if (w < 0) { *err_no = errno; return -1; }
                continue;
            }
            *err_no = errno;
            return -1;
        }
        sent += (size_t)r;
    }
    return 1;
}

/* ── pending (unacknowledged) frames ─────────────────────────────────────── */

static void pending_clear(BxNetSock *s) {
    for (int i = 0; i < s->pending_count; i++) bx_free(s->pending[i].data);
    bx_free(s->pending);
    s->pending = NULL;
    s->pending_count = 0;
    s->pending_cap = 0;
    s->pending_bytes = 0;
}

static int pending_add(BxNetSock *s, uint32_t tag, unsigned type,
                       const void *payload, uint32_t len) {
    if (s->pending_bytes + len > BX_NET_MAX_PENDING_BYTES) return 0;
    if (s->pending_count >= s->pending_cap) {
        int nc = s->pending_cap ? s->pending_cap * 2 : 8;
        NetPending *np = (NetPending *)bx_realloc(s->pending, (size_t)nc * sizeof(NetPending));
        if (!np) return 0;
        s->pending = np;
        s->pending_cap = nc;
    }
    unsigned char *copy = NULL;
    if (len > 0) {
        copy = (unsigned char *)bx_malloc(len);
        if (!copy) return 0;
        memcpy(copy, payload, len);
    }
    NetPending *p = &s->pending[s->pending_count++];
    p->tag = tag;
    p->type = type;
    p->len = len;
    p->data = copy;
    s->pending_bytes += len;
    return 1;
}

static void pending_remove_at(BxNetSock *s, int i) {
    s->pending_bytes -= s->pending[i].len;
    bx_free(s->pending[i].data);
    for (int j = i; j + 1 < s->pending_count; j++)
        s->pending[j] = s->pending[j + 1];
    s->pending_count--;
}

static int pending_remove_tag(BxNetSock *s, uint32_t tag) {
    for (int i = 0; i < s->pending_count; i++) {
        if (s->pending[i].tag == tag) { pending_remove_at(s, i); return 1; }
    }
    return 0;
}

static void pending_remove_type(BxNetSock *s, unsigned type) {
    for (int i = 0; i < s->pending_count; ) {
        if (s->pending[i].type == type) pending_remove_at(s, i);
        else i++;
    }
}

/* ── frame I/O ───────────────────────────────────────────────────────────── */

/* Write one complete frame to the socket.  Honours the test hooks: with
   test_drop > 0 the write is skipped entirely (as if the packet was lost);
   with test_dup > 0 the frame is written twice with the same tag/next_tag. */
static int write_frame(BxNetSock *s, unsigned type, uint32_t tag, uint32_t next,
                       const void *payload, uint32_t len, char *err, size_t cap) {
    unsigned char hdr[BX_NET_HEADER_BYTES];
    double deadline = now_s() + (sock_timeout(s) > 0.0 ? sock_timeout(s) : BX_NET_DEFAULT_TIMEOUT);
    bx_net_header_write(hdr, type, tag, next, len);

    int dropped = 0, dup = 0;
    if (s->test_drop > 0) { s->test_drop--; dropped = 1; }
    else if (s->test_dup > 0) { s->test_dup--; dup = 1; }

    if (dropped) return 1; /* pretend it went out on the wire and was lost */

    /* Header and payload go out as ONE write.  Two separate small writes can
       stall against TCP delayed ACKs / Nagle, which looks like a half-sent
       packet to a receiver with a short timeout. */
    size_t total = BX_NET_HEADER_BYTES + (size_t)len;
    unsigned char stackbuf[512];
    unsigned char *frame = total <= sizeof(stackbuf) ? stackbuf : (unsigned char *)malloc(total);
    if (!frame) { set_err(err, cap, "out of memory"); return 0; }
    memcpy(frame, hdr, BX_NET_HEADER_BYTES);
    if (len > 0) memcpy(frame + BX_NET_HEADER_BYTES, payload, len);

    for (int copy = 0; copy <= dup; copy++) {
        int to = 0, eno = 0;
        int r = write_all(s->fd, frame, total, deadline, &to, &eno);
        if (r != 1) {
            if (frame != stackbuf) free(frame);
            if (to) set_err(err, cap, "socket write timed out");
            else set_err(err, cap, "socket write failed: %s", strerror(eno));
            return 0;
        }
    }
    if (frame != stackbuf) free(frame);
    s->last_tx = now_s();
    return 1;
}

/* Send a frame with the next sequence tag; optionally remember it until an
   ACK arrives (retransmission source). */
static int send_seq(BxNetSock *s, unsigned type, const void *payload, uint32_t len,
                    int keep_pending, uint32_t *out_tag, char *err, size_t cap) {
    uint32_t tag = s->send_tag++;
    if (!write_frame(s, type, tag, s->send_tag, payload, len, err, cap)) return 0;
    if (out_tag) *out_tag = tag;
    if (keep_pending && !pending_add(s, tag, type, payload, len)) {
        set_err(err, cap, "out of memory queueing packet");
        return 0;
    }
    return 1;
}

/* Send a frame that is never retransmitted (ACK/PONG/CONNECT_OK/ERROR). */
static int send_now(BxNetSock *s, unsigned type, const void *payload, uint32_t len,
                    char *err, size_t cap) {
    uint32_t tag = s->send_tag++;
    return write_frame(s, type, tag, s->send_tag, payload, len, err, cap);
}

static int send_u32(BxNetSock *s, unsigned type, uint32_t value, int keep_pending,
                    char *err, size_t cap) {
    unsigned char p[4];
    put32(p, value);
    return send_seq(s, type, p, 4, keep_pending, NULL, err, cap);
}

static int send_u64_now(BxNetSock *s, unsigned type, uint64_t value,
                        char *err, size_t cap) {
    unsigned char p[8];
    put64(p, value);
    return send_now(s, type, p, 8, err, cap);
}

static int send_error_frame(BxNetSock *s, uint32_t code, char *err, size_t cap) {
    return send_u32(s, BX_NET_ERROR, code, 0, err, cap);
}

/* Retransmit every pending frame with its original tag/next_tag. */
static int pending_resend(BxNetSock *s, char *err, size_t cap) {
    for (int i = 0; i < s->pending_count; i++) {
        NetPending *p = &s->pending[i];
        if (!write_frame(s, p->type, p->tag, p->tag + 1, p->data, p->len, err, cap))
            return 0;
    }
    return 1;
}

/* ── Package ACK transfer state ──────────────────────────────────────────── */

static void out_clear(BxNetSock *s) {
    for (uint32_t i = 0; i < s->out.count; i++) {
        if (s->out.pkgs[i].data) bx_free(s->out.pkgs[i].data - BX_NET_PKG_FRAME_HEAD);
    }
    bx_free(s->out.pkgs);
    uint32_t keep_next = s->out_tid_next;
    memset(&s->out, 0, sizeof(s->out));
    s->out_tid_next = keep_next;
}

static void in_clear(BxNetSock *s) {
    for (uint32_t i = 0; i < s->in.cap; i++) bx_free(s->in.pkgs[i].data);
    bx_free(s->in.pkgs);
    bx_free(s->in.list_part_seen);
    bx_free(s->in.listed_map);
    memset(&s->in, 0, sizeof(s->in));
}

/* Free the handle's resources and return the slot to the table. */
static void sock_free(BxNetSock *s) {
    if (s->file_fp) { fclose(s->file_fp); s->file_fp = NULL; }
    if (s->fd >= 0) close(s->fd);
    pending_clear(s);
    out_clear(s);
    in_clear(s);
    bx_free(s->rx_frame);
    bx_free(s->rxbuf);
    memset(s, 0, sizeof(*s));
    s->state = ST_FREE;
    s->fd = -1;
}

/* Force-close after an unanswered wait: best-effort ERROR frame with
   TIMEOUT_FORCED_DISCONNECT, close the fd, free the handle, set *err. */
static int force_timeout_close(BxNetSock *s, char *err, size_t cap) {
    char scratch[64];
    if (s->fd >= 0 && s->state == ST_CONNECTED)
        send_error_frame(s, BX_NET_ERR_TIMEOUT_FORCED_DISCONNECT, scratch, sizeof(scratch));
    sock_free(s);
    set_err(err, cap, "timed out waiting for peer (TIMEOUT_FORCED_DISCONNECT); socket closed");
    return 0;
}

/* Allocate a fresh handle for fd. */
static BxNetSock *sock_alloc(int fd, int state) {
    BxNetSock *t = net_table();
    if (!t) return NULL;
    for (int i = 0; i < BX_NET_MAX_HANDLES; i++) {
        if (t[i].state == ST_FREE) {
            BxNetSock *s = &t[i];
            memset(s, 0, sizeof(*s));
            s->fd = fd;
            s->state = state;
            s->timeout = BX_NET_DEFAULT_TIMEOUT;
            s->heartbeat = BX_NET_DEFAULT_HEARTBEAT;
            s->send_tag = 1;
            s->recv_expected = 1;
            s->out_tid_next = 1;
            /* Frames are small request/response packets: don't let Nagle
               coalesce them behind delayed ACKs.  Harmless if not yet
               connected (option applies once the connection exists). */
            { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }
            return s;
        }
    }
    return NULL;
}

/* ── incoming frame handling ─────────────────────────────────────────────── */

/* Read one frame from the socket.  1 ok, 0 timeout (*timedout) or clean EOF
   (*eof, no bytes of this frame were read), -1 error/err set. */
static int recv_frame_raw(BxNetSock *s, BxFrame *f, double deadline,
                          int *timedout, int *eof, char *err, size_t cap) {
    const size_t maxbuf = BX_NET_MAX_PAYLOAD + BX_NET_HEADER_BYTES;
    if (!s->rx_frame) {
        /* header + payload live in one buffer so a small frame is a single recv() */
        s->rx_frame = (unsigned char *)bx_malloc(maxbuf);
        if (!s->rx_frame) { set_err(err, cap, "out of memory"); return -1; }
    }
    unsigned char *buf = s->rx_frame;

    /* The previous frame has been fully processed by now; drop its bytes and
       keep any bytes of this (or the next) frame that the last recv pulled in. */
    if (s->rx_consumed > 0) {
        size_t left = s->rx_stash - s->rx_consumed;
        if (left > 0) memmove(buf, buf + s->rx_consumed, left);
        s->rx_stash = left;
        s->rx_consumed = 0;
    }

    int to = 0, ce = 0;
    if (s->rx_stash < BX_NET_HEADER_BYTES) {
        size_t n = 0;
        /* read up to the whole buffer: any extra bytes belong to later frames
           and are kept in the stash instead of being thrown away */
        int r = read_into(s->fd, buf + s->rx_stash, BX_NET_HEADER_BYTES - s->rx_stash,
                          maxbuf - s->rx_stash, deadline, &to, &ce, &n);
        s->rx_stash += n;
        if (r == 0) { *timedout = 1; return 0; }
        if (r < 0) {
            if (ce) {
                if (s->rx_stash == 0) { *eof = 1; return 0; }
                set_err(err, cap, "connection closed in the middle of a packet header");
                return -1;
            }
            set_err(err, cap, "socket read failed: %s", strerror(errno));
            return -1;
        }
    }
    BxFrame h;
    if (!bx_net_header_parse(buf, BX_NET_HEADER_BYTES, &h, err, cap)) {
        s->rx_stash = 0;
        return -1;
    }
    size_t need = BX_NET_HEADER_BYTES + (size_t)h.length;
    if (s->rx_stash < need) {
        size_t n = 0;
        int r = read_into(s->fd, buf + s->rx_stash, need - s->rx_stash,
                          maxbuf - s->rx_stash, deadline, &to, &ce, &n);
        s->rx_stash += n;
        if (r == 0) {
            /* Partial frame then silence: we cannot resynchronise the stream,
               so the caller treats this as a fatal protocol/peer error. */
            set_err(err, cap, "timed out in the middle of a packet payload");
            return -1;
        }
        if (r < 0) {
            if (ce) set_err(err, cap, "connection closed in the middle of a packet payload");
            else set_err(err, cap, "socket read failed: %s", strerror(errno));
            return -1;
        }
    }
    *f = h;
    /* Payload sits right after the header inside the same buffer; the 13-byte
       header is never overwritten by the payload read any more. */
    f->payload = buf + BX_NET_HEADER_BYTES;
    s->rx_consumed = need;
    return 1;
}

static int rx_append(BxNetSock *s, const unsigned char *p, size_t n,
                     char *err, size_t cap) {
    if (n > BX_NET_MAX_RX_BUFFER || s->rxlen + n > BX_NET_MAX_RX_BUFFER) {
        set_err(err, cap,
                "receive buffer full (%u bytes unread); call net.recv() first",
                (unsigned)BX_NET_MAX_RX_BUFFER);
        return 0;
    }
    /* Unread bytes live at rxbuf[rxoff .. rxoff+rxlen).  Consumed head room
       is reclaimed by compaction before the buffer is grown, so a stream of
       small appends does not need a fresh copy of the whole remainder once
       the read offset has advanced. */
    if (s->rxoff + s->rxlen + n > s->rxcap) {
        if (s->rxoff > 0) {
            if (s->rxlen > 0) memmove(s->rxbuf, s->rxbuf + s->rxoff, s->rxlen);
            s->rxoff = 0;
        }
        if (s->rxlen + n > s->rxcap) {
            size_t nc = s->rxcap ? s->rxcap : 4096;
            while (nc < s->rxlen + n) nc *= 2;
            if (nc > BX_NET_MAX_RX_BUFFER) nc = BX_NET_MAX_RX_BUFFER;
            unsigned char *nb = (unsigned char *)bx_realloc(s->rxbuf, nc);
            if (!nb) { set_err(err, cap, "out of memory"); return 0; }
            s->rxbuf = nb;
            s->rxcap = nc;
        }
    }
    memcpy(s->rxbuf + s->rxoff + s->rxlen, p, n);
    s->rxlen += n;
    return 1;
}

/* ── Package ACK layer helpers ───────────────────────────────────────────── */

/* Send a retained package in place: the frame header and package header are
   written into the headroom in front of the data, then the whole frame goes
   out in one write_all().  Same test_drop / test_dup / tag semantics as
   write_frame(). */
static int out_send_pkg_owned(BxNetSock *s, uint32_t tid, uint32_t pid,
                              unsigned char *data, uint32_t len,
                              char *err, size_t cap) {
    unsigned char *base = data - BX_NET_PKG_FRAME_HEAD;
    double deadline = now_s() + (sock_timeout(s) > 0.0 ? sock_timeout(s) : BX_NET_DEFAULT_TIMEOUT);
    int dropped = 0, dup = 0;
    if (s->test_drop > 0) { s->test_drop--; dropped = 1; }
    else if (s->test_dup > 0) { s->test_dup--; dup = 1; }
    uint32_t tag = s->send_tag++;
    if (dropped) return 1; /* pretend it went out on the wire and was lost */

    size_t total = BX_NET_PKG_FRAME_HEAD + (size_t)len;
    bx_net_header_write(base, BX_NET_PACKAGE, tag, s->send_tag,
                        BX_NET_PKG_HDR + len);
    base[BX_NET_HEADER_BYTES] = 'P';
    put32(base + BX_NET_HEADER_BYTES + 1, tid);
    put32(base + BX_NET_HEADER_BYTES + 5, pid);
    for (int copy = 0; copy <= dup; copy++) {
        int to = 0, eno = 0;
        int r = write_all(s->fd, base, total, deadline, &to, &eno);
        if (r != 1) {
            if (to) set_err(err, cap, "socket write timed out");
            else set_err(err, cap, "socket write failed: %s", strerror(eno));
            return 0;
        }
    }
    s->last_tx = now_s();
    return 1;
}

static int out_begin(BxNetSock *s, int is_file, char *err, size_t cap) {
    if (s->out.active) {
        set_err(err, cap, "a package transfer is already open; call net.flush() first");
        return 0;
    }
    if (s->out_tid_next == 0) s->out_tid_next = 1;
    memset(&s->out, 0, sizeof(s->out));
    s->out.active = 1;
    s->out.tid = s->out_tid_next;
    s->out.is_file = is_file;
    return 1;
}

/* Append one package to the open outbound transfer and send it at once. */
static int out_add_package(BxNetSock *s, const unsigned char *data, uint32_t len,
                           char *err, size_t cap) {
    if (!s->out.active) return 0;
    if (s->out.count >= BX_NET_MAX_PKGS ||
        s->out.bytes + len > BX_NET_MAX_XFER_BYTES) {
        set_err(err, cap,
                "transfer exceeds the package limit (%u packages or %llu bytes)",
                (unsigned)BX_NET_MAX_PKGS, (unsigned long long)BX_NET_MAX_XFER_BYTES);
        return 0;
    }
    if (s->out.count == s->out.cap) {
        uint32_t nc = s->out.cap ? s->out.cap * 2 : 64;
        if (nc > BX_NET_MAX_PKGS) nc = BX_NET_MAX_PKGS;
        OutPkg *np = (OutPkg *)bx_realloc(s->out.pkgs, (size_t)nc * sizeof(OutPkg));
        if (!np) { set_err(err, cap, "out of memory"); return 0; }
        s->out.pkgs = np;
        s->out.cap = nc;
    }
    unsigned char *buf = (unsigned char *)bx_malloc(BX_NET_PKG_FRAME_HEAD + (size_t)len);
    if (!buf) { set_err(err, cap, "out of memory"); return 0; }
    unsigned char *copy = buf + BX_NET_PKG_FRAME_HEAD;
    if (len > 0) memcpy(copy, data, len);
    uint32_t pid = s->out.count;
    s->out.pkgs[pid].data = copy;
    s->out.pkgs[pid].len = len;
    s->out.count++;
    s->out.bytes += len;
    if (!out_send_pkg_owned(s, s->out.tid, pid, copy, len, err, cap)) {
        s->out.count--;
        s->out.bytes -= len;
        bx_free(buf);
        return 0;
    }
    return 1;
}

/* Payload of DONE: [flags:1][tid:4][total_pkgs:4] (9 bytes). */
static int send_done_frame(BxNetSock *s, uint32_t tid, uint32_t total,
                           uint8_t flags, char *err, size_t cap) {
    unsigned char pl[9];
    pl[0] = flags;
    put32(pl + 1, tid);
    put32(pl + 5, total);
    return send_now(s, BX_NET_DONE, pl, 9, err, cap);
}

/* Send DONE (or FILE_END for files) followed by every PACKAGE_LIST part.
   Used for the first pass and again on a confirmation timeout. */
static int out_send_done_and_list(BxNetSock *s, char *err, size_t cap) {
    OutXfer *o = &s->out;
    if (!o->active) return 1;
    if (o->is_file) {
        pending_remove_type(s, BX_NET_FILE_END);
        unsigned char ep[8];
        put64(ep, o->file_bytes);
        if (!send_seq(s, BX_NET_FILE_END, ep, 8, 1, NULL, err, cap)) return 0;
    } else {
        uint8_t flags = (o->count == 1) ? 1u : 0u; /* bit 0 = SINGLE */
        if (!send_done_frame(s, o->tid, o->count, flags, err, cap)) return 0;
    }
    /* Small non-file transfers with one package need no list; file transfers
       always need one so the receiver knows the package count. */
    if (!o->is_file && (o->count == 0 || o->count == 1)) {
        o->done_sent = 1;
        return 1;
    }
    uint32_t per = BX_NET_PL_MAX_IDS;
    if (per > BX_NET_MAX_PKGS) per = BX_NET_MAX_PKGS;
    uint32_t parts = (o->count + per - 1) / per;
    if (parts < 1) parts = 1;
    for (uint32_t part = 0; part < parts; part++) {
        uint32_t start = part * per;
        uint32_t cnt = o->count - start;
        if (cnt > per) cnt = per;
        size_t plen = BX_NET_PL_HDR + (size_t)cnt * 4u;
        unsigned char *pl = (unsigned char *)malloc(plen);
        if (!pl) { set_err(err, cap, "out of memory"); return 0; }
        pl[0] = 'L';
        put32(pl + 1, o->tid);
        put16(pl + 5, (uint16_t)part);
        put16(pl + 7, (uint16_t)parts);
        put32(pl + 9, o->count);
        put16(pl + 13, (uint16_t)cnt);
        for (uint32_t i = 0; i < cnt; i++) put32(pl + 15 + i * 4u, start + i);
        int ok = send_now(s, BX_NET_PACKAGE_LIST, pl, (uint32_t)plen, err, cap);
        free(pl);
        if (!ok) return 0;
    }
    o->done_sent = 1;
    return 1;
}

static int in_ensure_slot(BxNetSock *s, uint32_t pid) {
    if (pid >= BX_NET_MAX_PKGS) return 0;
    if (pid < s->in.cap) return 1;
    uint32_t nc = s->in.cap ? s->in.cap : 64;
    while (nc <= pid) nc *= 2;
    if (nc > BX_NET_MAX_PKGS) nc = BX_NET_MAX_PKGS;
    InPkg *np = (InPkg *)bx_realloc(s->in.pkgs, (size_t)nc * sizeof(InPkg));
    if (!np) return 0;
    memset(np + s->in.cap, 0, (size_t)(nc - s->in.cap) * sizeof(InPkg));
    s->in.pkgs = np;
    s->in.cap = nc;
    return 1;
}

/* Begin an inbound transfer.  The transfer id must be the next one after the
   last completed transfer (or 1 for the first). */
static int in_begin(BxNetSock *s, uint32_t tid, int is_file, char *err, size_t cap) {
    uint32_t want = s->in_last_valid ? s->in_last_tid + 1u : 1u;
    if (tid != want) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_TRANSFER, scratch, sizeof(scratch));
        set_err(err, cap, "unexpected transfer id %lu (expected %lu)",
                (unsigned long)tid, (unsigned long)want);
        return 0;
    }
    in_clear(s);
    s->in.active = 1;
    s->in.tid = tid;
    s->in.is_file = is_file;
    if (is_file && s->file_end_seen) {
        s->in.file_done = 1;
        s->in.file_end_bytes = s->file_end_announced;
    }
    return 1;
}

/* Send one MISSING_LIST per part covering every package in 0..total-1 that is
   not stored yet. */
static int in_send_missing_list(BxNetSock *s, char *err, size_t cap) {
    InXfer *in = &s->in;
    uint32_t total = in->total;
    uint32_t nmiss = 0;
    for (uint32_t i = 0; i < total; i++)
        if (i >= in->cap || !in->pkgs[i].present) nmiss++;
    if (nmiss == 0) return 1;
    uint32_t per = BX_NET_ML_MAX_IDS;
    uint32_t parts = (nmiss + per - 1) / per;
    if (parts > 65535u) parts = 65535u;
    uint32_t *ids = (uint32_t *)malloc((size_t)per * sizeof(uint32_t));
    if (!ids) { set_err(err, cap, "out of memory"); return 0; }
    uint32_t part = 0, cnt = 0;
    for (uint32_t i = 0; i <= total; i++) {
        int missing = (i < total) && (i >= in->cap || !in->pkgs[i].present);
        if (missing && cnt < per && part < parts) {
            ids[cnt++] = i;
        }
        if ((!missing || cnt == per || i == total) && cnt > 0) {
            size_t plen = BX_NET_ML_HDR + (size_t)cnt * 4u;
            unsigned char *pl = (unsigned char *)malloc(plen);
            if (!pl) { free(ids); set_err(err, cap, "out of memory"); return 0; }
            pl[0] = 'M';
            put32(pl + 1, in->tid);
            put16(pl + 5, (uint16_t)part);
            put16(pl + 7, (uint16_t)parts);
            put16(pl + 9, (uint16_t)cnt);
            for (uint32_t k = 0; k < cnt; k++) put32(pl + 11 + k * 4u, ids[k]);
            int ok = send_now(s, BX_NET_MISSING_LIST, pl, (uint32_t)plen, err, cap);
            free(pl);
            if (!ok) { free(ids); return 0; }
            part++;
            cnt = 0;
        }
    }
    free(ids);
    in->recovering = 1;
    return 1;
}

/* Hand every contiguous package starting at next_deliver to the application
   (plain receive buffer) or the open file, then free its slot. */
static int in_deliver_ready(BxNetSock *s, char *err, size_t cap) {
    InXfer *in = &s->in;
    /* Deliver the contiguous prefix without waiting for DONE: `total` may
       still be unknown while packages are streaming in. */
    while (in->next_deliver < in->cap &&
           in->pkgs[in->next_deliver].present &&
           in->pkgs[in->next_deliver].data != NULL) {
        InPkg *p = &in->pkgs[in->next_deliver];
        if (in->is_file) {
            if (!s->file_active || !s->file_fp) {
                set_err(err, cap, "file package arrived outside a file transfer");
                return 0;
            }
            if (p->len > 0 && fwrite(p->data, 1, p->len, s->file_fp) != p->len) {
                set_err(err, cap, "net.recv_file: cannot write to file: %s", strerror(errno));
                return 0;
            }
            if ((unsigned long long)p->len > s->file_expected - s->file_total) {
                char scratch[64];
                send_error_frame(s, BX_NET_ERR_SIZE_MISMATCH, scratch, sizeof(scratch));
                set_err(err, cap, "file data exceeds the announced file size (SIZE_MISMATCH)");
                return 0;
            }
            s->file_total += p->len;
        } else {
            if (!rx_append(s, p->data, p->len, err, cap)) return 0;
        }
        bx_free(p->data);
        p->data = NULL;
        p->len = 0;
        /* present stays 1: the package was received and handed over; the
           slot no longer holds data, and duplicates are still re-ACKed. */
        in->next_deliver++;
    }
    return 1;
}

/* Record the completed transfer as a tombstone and release all its memory. */
static void in_retire(BxNetSock *s, uint64_t bytes) {
    s->in_last_valid = 1;
    s->in_last_tid = s->in.tid;
    s->in_last_total = s->in.total;
    s->in_last_file = s->in.is_file;
    s->in_last_bytes = bytes;
    in_clear(s);
}

/* If every package is present (and, for files, FILE_END has been seen and the
   byte counts agree), send the final confirmation and retire the transfer.
   Returns 1 = completed, 0 = waiting, -1 = error. */
static int in_try_complete(BxNetSock *s, char *err, size_t cap) {
    InXfer *in = &s->in;
    if (!in->active || !in->have_total || !in->list_done) return 0;
    if (in->nrecv != in->total) return 0;
    if (!in->is_file) {
        unsigned char pl[8];
        put32(pl, in->tid);
        put32(pl + 4, in->total);
        if (!send_now(s, BX_NET_TRANSFER_OK, pl, 8, err, cap)) return -1;
        in_retire(s, in->bytes);
        return 1;
    }
    if (!in->file_done) return 0;
    if (s->file_total != s->file_expected ||
        in->file_end_bytes != s->file_expected) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_SIZE_MISMATCH, scratch, sizeof(scratch));
        set_err(err, cap,
                "net.recv_file: size mismatch (announced %llu, sent %llu, received %llu) (SIZE_MISMATCH)",
                s->file_expected, (unsigned long long)in->file_end_bytes, s->file_total);
        return -1;
    }
    if (s->file_fp) { fclose(s->file_fp); s->file_fp = NULL; }
    s->file_active = 0;
    unsigned char okp[8];
    put64(okp, (uint64_t)s->file_total);
    if (!send_now(s, BX_NET_FILE_END_OK, okp, 8, err, cap)) return -1;
    s->in_file_completed = 1;
    uint64_t total = s->file_total;
    in_retire(s, total);
    return 1;
}

/* Handle an incoming PACKAGE.  Returns 1 = ok, 0 = protocol error with err
   set (the frame was well formed but the transfer state rejected it). */
static int in_on_package(BxNetSock *s, const BxFrame *f, char *err, size_t cap) {
    uint32_t tid = 0, pid = 0, dlen = 0;
    const unsigned char *data = NULL;
    if (!bx_net_parse_package(f->payload, f->length, &tid, &pid, &data, &dlen)) {
        set_err(err, cap, "malformed PACKAGE packet");
        return 0;
    }

    InXfer *in = &s->in;
    if (!in->active) {
        if (s->in_last_valid && tid == s->in_last_tid) return 1; /* late duplicate */
        int is_file = s->in_expect_file;
        if (!in_begin(s, tid, is_file, err, cap)) return 0;
        s->in_expect_file = 0;
        in = &s->in;
    } else if (tid != in->tid) {
        if (s->in_last_valid && tid == s->in_last_tid) return 1;
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_TRANSFER, scratch, sizeof(scratch));
        set_err(err, cap, "PACKAGE for unexpected transfer id %lu (active %lu)",
                (unsigned long)tid, (unsigned long)in->tid);
        return 0;
    }
    if (in->have_total && pid >= in->total) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_PACKAGE, scratch, sizeof(scratch));
        set_err(err, cap, "PACKAGE id %lu outside transfer (%lu packages)",
                (unsigned long)pid, (unsigned long)in->total);
        return 0;
    }
    if (!in_ensure_slot(s, pid)) {
        set_err(err, cap, "out of memory");
        return 0;
    }
    if (in->pkgs[pid].present) {
        /* Duplicate: never store twice.  During recovery re-ACK so the sender
           can retire its retained copy. */
        if (in->recovering) {
            unsigned char pl[8];
            put32(pl, in->tid);
            put32(pl + 4, pid);
            if (!send_now(s, BX_NET_PKG_ACK, pl, 8, err, cap)) return 0;
        }
        return 1;
    }
    if (in->bytes + dlen > BX_NET_MAX_XFER_BYTES) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_TRANSFER_TOO_LARGE, scratch, sizeof(scratch));
        set_err(err, cap, "incoming transfer exceeds the %llu byte limit",
                (unsigned long long)BX_NET_MAX_XFER_BYTES);
        return 0;
    }
    unsigned char *copy = NULL;
    if (dlen > 0) {
        copy = (unsigned char *)bx_malloc(dlen);
        if (!copy) { set_err(err, cap, "out of memory"); return 0; }
        memcpy(copy, data, dlen);
    }
    in->pkgs[pid].data = copy;
    in->pkgs[pid].len = dlen;
    in->pkgs[pid].present = 1;
    in->nrecv++;
    in->bytes += dlen;

    if (!in_deliver_ready(s, err, cap)) return 0;
    if (in->recovering) {
        unsigned char pl[8];
        put32(pl, in->tid);
        put32(pl + 4, pid);
        if (!send_now(s, BX_NET_PKG_ACK, pl, 8, err, cap)) return 0;
    }
    if (in_try_complete(s, err, cap) < 0) return 0;
    return 1;
}

static int in_on_done(BxNetSock *s, const BxFrame *f, char *err, size_t cap) {
    if (f->length != 9) { set_err(err, cap, "malformed DONE packet"); return 0; }
    uint32_t flags32 = 0, tid = 0, total = 0;
    if (!bx_net_parse_done(f->payload, f->length, &flags32, &tid, &total)) {
        send_error_frame(s, BX_NET_ERR_PROTOCOL, NULL, 0);
        set_err(err, cap, "unknown DONE flags 0x%x", (unsigned)f->payload[0]);
        return 0;
    }
    uint8_t flags = (uint8_t)flags32;
    if (total > BX_NET_MAX_PKGS) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_TRANSFER_TOO_LARGE, scratch, sizeof(scratch));
        set_err(err, cap, "DONE announces %lu packages, above limit %u",
                (unsigned long)total, (unsigned)BX_NET_MAX_PKGS);
        return 0;
    }
    if ((flags & 1u) && total != 1) {
        send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
        set_err(err, cap, "DONE SINGLE flag with %lu packages", (unsigned long)total);
        return 0;
    }
    /* Duplicate DONE after completion: answer TRANSFER_OK again. */
    if (s->in_last_valid && tid == s->in_last_tid && !s->in.active) {
        unsigned char pl[8];
        put32(pl, tid);
        put32(pl + 4, s->in_last_total);
        return send_now(s, BX_NET_TRANSFER_OK, pl, 8, err, cap);
    }
    InXfer *in = &s->in;
    if (!in->active) {
        if (!in_begin(s, tid, s->in_expect_file, err, cap)) return 0;
        s->in_expect_file = 0;
        in = &s->in;
    } else if (in->tid != tid) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_TRANSFER, scratch, sizeof(scratch));
        set_err(err, cap, "DONE for unexpected transfer id %lu", (unsigned long)tid);
        return 0;
    }
    if (in->have_total && in->total != total) {
        send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
        set_err(err, cap, "DONE total %lu conflicts with earlier total %lu",
                (unsigned long)total, (unsigned long)in->total);
        return 0;
    }
    in->total = total;
    in->have_total = 1;
    /* A single-package transfer carries no list; the SINGLE flag confirms it. */
    if (total == 1 && (flags & 1u)) in->list_done = 1;
    /* A zero-package transfer is valid and completes right away. */
    if (total == 0) in->list_done = 1;
    if (!in_deliver_ready(s, err, cap)) return 0;
    if (in->have_total && in->list_done) {
        if (in->nrecv == in->total) {
            if (in_try_complete(s, err, cap) < 0) return 0;
        } else {
            if (!in_send_missing_list(s, err, cap)) return 0;
        }
    }
    return 1;
}

static int in_on_list_part(BxNetSock *s, const BxFrame *f, char *err, size_t cap) {
    if (f->length < BX_NET_PL_HDR || f->payload[0] != 'L') {
        set_err(err, cap, "malformed PACKAGE_LIST packet");
        return 0;
    }
    uint32_t tid = 0, part = 0, parts = 0, total = 0, cnt = 0;
    if (!bx_net_parse_list_part(f->payload, f->length, &tid, &part, &parts,
                                &total, &cnt)) {
        send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
        set_err(err, cap, "malformed PACKAGE_LIST part");
        return 0;
    }
    InXfer *in = &s->in;
    if (s->in_last_valid && tid == s->in_last_tid && !in->active) return 1;
    if (!in->active) {
        if (!in_begin(s, tid, s->in_expect_file, err, cap)) return 0;
        s->in_expect_file = 0;
        in = &s->in;
    } else if (in->tid != tid) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_TRANSFER, scratch, sizeof(scratch));
        set_err(err, cap, "PACKAGE_LIST for unexpected transfer id %lu", (unsigned long)tid);
        return 0;
    }
    if (in->list_parts == 0) {
        in->list_parts = parts;
        in->list_total = total;
        in->list_part_seen = (unsigned char *)bx_calloc(parts, 1);
        if (total > 0) in->listed_map = (unsigned char *)bx_calloc(total, 1);
        if (!in->list_part_seen || (total > 0 && !in->listed_map)) {
            set_err(err, cap, "out of memory");
            return 0;
        }
    } else if (in->list_parts != parts || in->list_total != total) {
        send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
        set_err(err, cap, "inconsistent PACKAGE_LIST headers");
        return 0;
    }
    if (in->have_total && in->total != total) {
        send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
        set_err(err, cap, "PACKAGE_LIST total conflicts with DONE total");
        return 0;
    }
    in->total = total;
    in->have_total = 1;
    if (total > 0 && !in_ensure_slot(s, total - 1)) {
        set_err(err, cap, "out of memory");
        return 0;
    }
    /* Track which ids were listed with a per-slot marker: reuse present? No —
       keep a separate bit in list_part_seen only for parts; listed ids are
       validated for range and counted uniquely via a bitmap allocated lazily. */
    if (in->list_part_seen[part]) return 1; /* repeated list part: already applied */
    in->list_part_seen[part] = 1;
    in->list_parts_seen++;
    /* Every id must appear exactly once across all parts. */
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t id = get32(f->payload + 15 + (size_t)i * 4u);
        if (id >= total) {
            send_error_frame(s, BX_NET_ERR_UNKNOWN_PACKAGE, NULL, 0);
            set_err(err, cap, "PACKAGE_LIST id %lu outside transfer (%lu packages)",
                    (unsigned long)id, (unsigned long)total);
            return 0;
        }
        if (in->listed_map[id]) {
            send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
            set_err(err, cap, "PACKAGE_LIST repeats package id %lu", (unsigned long)id);
            return 0;
        }
        in->listed_map[id] = 1;
        in->listed_count++;
    }
    if (in->list_parts_seen == in->list_parts && !in->list_done) {
        if (in->listed_count != total) {
            send_error_frame(s, BX_NET_ERR_LIST_INVALID, NULL, 0);
            set_err(err, cap, "PACKAGE_LIST lists %lu entries for %lu packages",
                    (unsigned long)in->listed_count, (unsigned long)total);
            return 0;
        }
        in->list_done = 1;
        /* Deliver anything that became contiguous while waiting for the list. */
        if (!in_deliver_ready(s, err, cap)) return 0;
        if (in->nrecv == in->total) {
            if (in_try_complete(s, err, cap) < 0) return 0;
        } else if (!in_send_missing_list(s, err, cap)) {
            return 0;
        }
    }
    return 1;
}

/* Sender side of MISSING_LIST: resend exactly the packages named, keeping
   the same transfer/package ids (new frame tags). */
static int out_on_missing_list(BxNetSock *s, const BxFrame *f, char *err, size_t cap) {
    if (f->length < BX_NET_ML_HDR || f->payload[0] != 'M') {
        set_err(err, cap, "malformed MISSING_LIST packet");
        return 0;
    }
    uint32_t tid = 0, part = 0, parts = 0, cnt = 0;
    if (!bx_net_parse_missing_list(f->payload, f->length, &tid, &part, &parts, &cnt)) {
        set_err(err, cap, "malformed MISSING_LIST part");
        return 0;
    }
    OutXfer *o = &s->out;
    if (!o->active || o->tid != tid) {
        char scratch[64];
        send_error_frame(s, BX_NET_ERR_UNKNOWN_TRANSFER, scratch, sizeof(scratch));
        set_err(err, cap, "MISSING_LIST for unknown transfer id %lu", (unsigned long)tid);
        return 0;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t pid = get32(f->payload + 11 + (size_t)i * 4u);
        if (pid >= o->count) {
            char scratch[64];
            send_error_frame(s, BX_NET_ERR_UNKNOWN_PACKAGE, scratch, sizeof(scratch));
            set_err(err, cap, "MISSING_LIST asks for unknown package %lu", (unsigned long)pid);
            return 0;
        }
        if (!out_send_pkg_owned(s, o->tid, pid, o->pkgs[pid].data, o->pkgs[pid].len, err, cap))
            return 0;
    }
    s->last_tx = now_s();
    return 1;
}

/* Reply to a packet whose tag was already seen.  Crucially a duplicate DATA
   is NOT applied again — it only re-sends the DATA_ACK so the sender stops
   retransmitting. */
static int answer_duplicate(BxNetSock *s, const BxFrame *f, char *err, size_t cap) {
    switch (f->type) {
        case BX_NET_DATA:          return send_u32(s, BX_NET_DATA_ACK, f->tag, 0, err, cap);
        case BX_NET_PING: {
            uint32_t id = f->length >= 4 ? get32(f->payload) : f->tag;
            return send_u32(s, BX_NET_PONG, id, 0, err, cap);
        }
        case BX_NET_DISCONNECT:    return send_now(s, BX_NET_DISCONNECT_OK, NULL, 0, err, cap);
        case BX_NET_FILE_START:    return send_u64_now(s, BX_NET_FILE_START_OK, s->file_expected, err, cap);
        case BX_NET_FILE_END:      return send_u64_now(s, BX_NET_FILE_END_OK, s->file_total, err, cap);
        default:                   return 1; /* idempotent/no reply needed */
    }
}

/* Read and process one incoming frame.
 *
 * mode 0: user data  — DATA is buffered and ACKed, returns 1 on data/EOF
 * mode 1: file recv — FILE_START / FILE_END are handed to the caller in
 *                     s->uf_* and return 1; DATA is a protocol error
 * mode 2: control   — DATA is ACKed and discarded (flush / close / handshake)
 * mode 3: drain     — like mode 0, but a FILE_START / FILE_END frame is left
 *                     unread in the stream and reported as return value 2,
 *                     so net.recv()'s post-read drain never consumes the
 *                     start of a file transfer that the next net.recv_file()
 *                     must see (the peer may start sending it right after
 *                     the ACK this drain sends).
 *
 * Returns: 1 = caller event, 0 = frame consumed (*progress=1) or timeout
 * (*timedout=1) or EOF (*eof=1), 2 = mode-3 file frame deferred, -1 = error.
 */
static int pump_once(BxNetSock *s, int mode, double deadline,
                     int *timedout, int *eof, int *progress,
                     char *err, size_t cap) {
    BxFrame f;
    int to = 0, ce = 0;
    int r = recv_frame_raw(s, &f, deadline, &to, &ce, err, cap);
    if (r < 0) return -1;
    if (r == 0) {
        if (ce) { *eof = 1; s->peer_eof = 1; return 0; }
        *timedout = 1;
        return 0;
    }
    /* mode 3: leave a file-transfer frame in the stream untouched so the
       next recv_file() sees it in mode 1.  Its bytes stay in rx_frame /
       rx_stash because rx_consumed is reset, so recv_frame_raw() re-parses
       the same frame on the next call. */
    if (mode == 3 && (f.type == BX_NET_FILE_START || f.type == BX_NET_FILE_END)) {
        s->rx_consumed = 0;
        return 2;
    }
    *progress = 1;

    /* Sequence check (legacy DATA/DATA_ACK compatibility mode only).  In the
       normal Package ACK mode a frame's header tag never gates dispatch:
       packages are identified by (transfer_id, pkg_id), and ACK/PONG frames
       consume tags too, so a single lost ACK would otherwise cascade into a
       false gap and the receiver would drop later packages before batch
       verification could ever see them. */
    if (s->legacy && s->recv_started) {
        if (f.tag < s->recv_expected) {
            /* Duplicate/retransmission: re-ACK only, never re-apply. */
            s->retries = 0;
            return answer_duplicate(s, &f, err, cap) ? 0 : -1;
        }
        if (f.tag != s->recv_expected) {
            /* Gap: tell the sender once, then wait for its resend.  We do not
               run any retransmission logic here — the sender's own timeout
               resend fills the hole, this just makes the gap known at once. */
            if (!s->gap_sent) {
                unsigned char pl[4];
                put32(pl, s->recv_expected);
                if (!send_now(s, BX_NET_ERROR, pl, 4, err, cap)) return -1;
                s->gap_sent = 1;
            }
            return 0;
        }
    }
    s->recv_started = 1;
    s->recv_expected = f.next_tag;
    s->gap_sent = 0;
    s->last_rx = now_s();
    s->retries = 0;

    if (s->state == ST_CONNECTING && f.type != BX_NET_CONNECT_OK &&
        f.type != BX_NET_ERROR) {
        set_err(err, cap, "unexpected %s packet during handshake",
                bx_net_type_name(f.type));
        return -1;
    }

    switch (f.type) {
        case BX_NET_CONNECT_OK: {
            if (f.length != 4) {
                set_err(err, cap, "malformed CONNECT_OK packet");
                return -1;
            }
            uint32_t cs = get32(f.payload);
            if (cs < BX_NET_MIN_CHUNK || cs > BX_NET_MAX_CHUNK ||
                !net_is_standard_size(cs)) {
                set_err(err, cap, "CONNECT_OK proposed unsupported chunk size %lu",
                        (unsigned long)cs);
                return -1;
            }
            s->chunk = cs;
            s->state = ST_CONNECTED;
            s->retries = 0;
            pending_remove_type(s, BX_NET_CONNECT);
            return 0;
        }
        case BX_NET_PING: {
            uint32_t id = f.length >= 4 ? get32(f.payload) : f.tag;
            return send_u32(s, BX_NET_PONG, id, 0, err, cap) ? 0 : -1;
        }
        case BX_NET_PONG: {
            if (f.length == 4) {
                uint32_t id = get32(f.payload);
                pending_remove_tag(s, id);
                if (s->ping_outstanding && id == s->ping_tag) s->ping_outstanding = 0;
            }
            s->retries = 0;
            return 0;
        }
        case BX_NET_DATA_ACK: {
            if (f.length == 4) pending_remove_tag(s, get32(f.payload));
            return 0;
        }
        case BX_NET_DATA: {
            if (s->state != ST_CONNECTED) {
                char scratch[64];
                send_error_frame(s, BX_NET_ERR_PROTOCOL, scratch, sizeof(scratch));
                set_err(err, cap, "unexpected DATA packet in this context");
                return -1;
            }
            if (mode == 1) {
                /* file receive: ACK, then append to the open file */
                if (!s->file_active || !s->file_fp) {
                    /* DATA that precedes the file (legacy per-frame mode):
                       ACK and queue it like a normal recv so recv_file() can
                       refuse to overtake it; the connection stays usable. */
                    if (!rx_append(s, f.payload, f.length, err, cap)) return -1;
                    if (!send_u32(s, BX_NET_DATA_ACK, f.tag, 0, err, cap)) return -1;
                    return 0;
                }
                if (!send_u32(s, BX_NET_DATA_ACK, f.tag, 0, err, cap)) return -1;
                if ((unsigned long long)f.length > s->file_expected - s->file_total) {
                    char scratch[64];
                    send_error_frame(s, BX_NET_ERR_SIZE_MISMATCH, scratch, sizeof(scratch));
                    set_err(err, cap, "file data exceeds the announced file size (SIZE_MISMATCH)");
                    return -1;
                }
                if (f.length > 0 && fwrite(f.payload, 1, f.length, s->file_fp) != f.length) {
                    set_err(err, cap, "net.recv_file: cannot write to file: %s", strerror(errno));
                    return -1;
                }
                s->file_total += f.length;
                return 0;
            }
            if (!send_u32(s, BX_NET_DATA_ACK, f.tag, 0, err, cap)) return -1;
            if (mode == 0 || mode == 3) {
                if (!rx_append(s, f.payload, f.length, err, cap)) return -1;
                return 1;
            }
            return 0; /* mode 2: ACK and discard */
        }
        case BX_NET_FILE_START_OK:
        case BX_NET_FILE_END_OK: {
            if (mode == 1) {
                if (f.length > sizeof(s->uf)) {
                    set_err(err, cap, "%s packet payload too large",
                            bx_net_type_name(f.type));
                    return -1;
                }
                memcpy(s->uf, f.payload, f.length);
                s->uf_len = f.length;
                s->uf_type = f.type;
                return 1;
            }
            /* Acks for our own send_file: retire the pending request frame. */
            if (f.type == BX_NET_FILE_START_OK) {
                pending_remove_type(s, BX_NET_FILE_START);
            } else {
                pending_remove_type(s, BX_NET_FILE_END);
                if (s->out.active && s->out.is_file) {
                    uint32_t tid = s->out.tid;
                    out_clear(s);
                    s->out_tid_next = tid + 1u;
                }
            }
            return 0;
        }
        case BX_NET_FILE_START:
        case BX_NET_FILE_END: {
            if (mode != 1) {
                char scratch[64];
                send_error_frame(s, BX_NET_ERR_PROTOCOL, scratch, sizeof(scratch));
                set_err(err, cap, "unexpected %s packet outside a file transfer",
                        bx_net_type_name(f.type));
                return -1;
            }
            if (f.length > sizeof(s->uf)) {
                set_err(err, cap, "%s packet payload too large",
                        bx_net_type_name(f.type));
                return -1;
            }
            memcpy(s->uf, f.payload, f.length);
            s->uf_len = f.length;
            s->uf_type = f.type;
            return 1;
        }
        case BX_NET_PACKAGE: {
            if (s->state != ST_CONNECTED) {
                char scratch[64];
                send_error_frame(s, BX_NET_ERR_PROTOCOL, scratch, sizeof(scratch));
                set_err(err, cap, "unexpected PACKAGE packet in this context");
                return -1;
            }
            /* A PACKAGE for a plain data transfer that arrives while the
               caller is waiting in recv_file() is a message sent before the
               file: in_on_package buffers it into rxbuf (in_deliver_ready)
               exactly as during net.recv(), and recv_file() notices the
               unread data and refuses to overtake it. */
            if (!in_on_package(s, &f, err, cap)) return -1;
            /* Data may now sit in rxbuf; always consumed from the pump's view
               so flush() never mistakes it for a peer close. */
            return 0;
        }
        case BX_NET_PACKAGE_LIST: {
            if (!in_on_list_part(s, &f, err, cap)) return -1;
            return 0;
        }
        case BX_NET_MISSING_LIST: {
            if (!out_on_missing_list(s, &f, err, cap)) return -1;
            return 0;
        }
        case BX_NET_DONE: {
            if (!in_on_done(s, &f, err, cap)) return -1;
            return 0;
        }
        case BX_NET_TRANSFER_OK: {
            uint32_t tid = 0, total = 0;
            if (!bx_net_parse_xfer_ok(f.payload, f.length, &tid, &total)) {
                set_err(err, cap, "malformed TRANSFER_OK packet");
                return -1;
            }
            if (s->out.active && s->out.tid == tid && !s->out.is_file &&
                total == s->out.count) {
                out_clear(s);
                s->out_tid_next = tid + 1u;
            }
            return 0;
        }
        case BX_NET_PKG_ACK: {
            /* Informational: the final TRANSFER_OK (or FILE_END_OK) is the
               confirmation and implicitly ACKs any lost PKG_ACK. */
            return 0;
        }
        case BX_NET_DISCONNECT: {
            char scratch[64];
            send_now(s, BX_NET_DISCONNECT_OK, NULL, 0, scratch, sizeof(scratch));
            s->peer_eof = 1;
            if (mode == 1) { *eof = 1; return 0; }
            return 1;
        }
        case BX_NET_DISCONNECT_OK: {
            s->peer_eof = 1;
            s->state = ST_EOF;
            if (mode == 1) { *eof = 1; return 0; }
            return 1;
        }
        case BX_NET_ERROR: {
            uint32_t code = f.length >= 4 ? get32(f.payload) : 0;
            if (code == BX_NET_ERR_TAG_GAP) {
                /* The peer noticed a gap: resend everything pending now. */
                if (!pending_resend(s, err, cap)) return -1;
                return 0;
            }
            set_err(err, cap, "peer reported error %s (code %lu)",
                    net_reason_name(code), (unsigned long)code);
            return -1;
        }
        default:
            set_err(err, cap, "unexpected %s packet", bx_net_type_name(f.type));
            return -1;
    }
}

/* Complete the client side of the CONNECT / CONNECT_OK handshake (sending
   CONNECT was done in bx_net_connect).  Resends CONNECT on timeout; after
   BX_NET_MAX_RETRIES unanswered timeouts the socket is force-closed. */
static int ensure_ready(BxNetSock *s, char *err, size_t cap) {
    if (s->state == ST_CONNECTED || s->state == ST_EOF) return 1;
    if (s->state != ST_CONNECTING) {
        set_err(err, cap, "socket is not connected");
        return 0;
    }
    int retries = 0;
    /* N2: one absolute deadline bounds the handshake; unrelated frames no
       longer reset the retry counter. */
    double tmo = sock_timeout(s);
    double abs_dl = net_loop_abs_deadline(tmo);
    for (;;) {
        if (net_stopped()) return 0;
        double now = now_s();
        if (abs_dl > 0.0 && now >= abs_dl)
            return force_timeout_close(s, err, cap);
        double deadline = net_loop_slice(now, tmo, abs_dl);
        int to = 0, ce = 0, prog = 0;
        int r = pump_once(s, 2, deadline, &to, &ce, &prog, err, cap);
        if (r < 0) return 0;
        if (s->state == ST_CONNECTED) return 1;
        if (r == 0 && ce) {
            set_err(err, cap, "peer closed the connection during the handshake");
            return 0;
        }
        if (prog) continue;
        if (++retries > BX_NET_MAX_RETRIES)
            return force_timeout_close(s, err, cap);
        if (!pending_resend(s, err, cap)) return 0;
    }
}

/* ── TCP plumbing ────────────────────────────────────────────────────────── */

int bx_net_open_tcp(int *out, char *err, size_t cap) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        set_err(err, cap, "net.tcp: cannot create socket: %s", strerror(errno));
        return 0;
    }
    if (set_nonblock(fd) < 0) {
        set_err(err, cap, "net.tcp: cannot configure socket: %s", strerror(errno));
        close(fd);
        return 0;
    }
    BxNetSock *s = sock_alloc(fd, ST_MASTER);
    if (!s) {
        close(fd);
        set_err(err, cap, "net.tcp: too many open network handles (limit %d)",
                BX_NET_MAX_HANDLES);
        return 0;
    }
    *out = handle_of(s);
    return 1;
}

int bx_net_bind(int sock, const char *host, int port, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.bind: invalid socket handle %d", sock); return 0; }
    if (s->state != ST_MASTER) {
        set_err(err, cap, "net.bind: socket is already bound or connected");
        return 0;
    }
    if (port < 0 || port > 65535) {
        set_err(err, cap, "net.bind: port %d out of range (0..65535)", port);
        return 0;
    }

    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    const char *node = (host && host[0]) ? host : NULL;
    int gai = getaddrinfo(node, portbuf, &hints, &res);
    if (gai != 0 || !res) {
        set_err(err, cap, "net.bind: cannot resolve '%s': %s",
                node ? node : "*", gai_strerror(gai));
        return 0;
    }

    int bound = 0, saved = 0;
    for (struct addrinfo *ai = res; ai && !bound; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) { saved = errno; continue; }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (set_nonblock(fd) < 0) { saved = errno; close(fd); continue; }
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            if (s->fd >= 0) close(s->fd);
            s->fd = fd;
            s->state = ST_BOUND;
            bound = 1;
        } else {
            saved = errno;
            close(fd);
        }
    }
    freeaddrinfo(res);
    if (!bound) {
        set_err(err, cap, "net.bind: cannot bind %s:%d: %s",
                node ? node : "*", port, strerror(saved));
        return 0;
    }
    return 1;
}

int bx_net_listen(int sock, int backlog, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.listen: invalid socket handle %d", sock); return 0; }
    if (s->state != ST_BOUND) {
        set_err(err, cap, "net.listen: socket must be bound before listen");
        return 0;
    }
    if (backlog < 1) backlog = 1;
    if (backlog > 1024) backlog = 1024;
    if (listen(s->fd, backlog) != 0) {
        set_err(err, cap, "net.listen: %s", strerror(errno));
        return 0;
    }
    s->state = ST_LISTENING;
    return 1;
}

int bx_net_local_port(int sock) {
    BxNetSock *s = sock_at(sock);
    if (!s || s->fd < 0) return -1;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(s->fd, (struct sockaddr *)&ss, &sl) != 0) return -1;
    if (ss.ss_family == AF_INET)
        return (int)ntohs(((struct sockaddr_in *)&ss)->sin_port);
    if (ss.ss_family == AF_INET6)
        return (int)ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    return -1;
}

/* Server side of the framed handshake: read CONNECT, negotiate (or validate
   FORCE), reply CONNECT_OK (or ERROR) and return the connected handle. */
static int accept_handshake(BxNetSock *s, int *out, char *err, size_t cap) {
    double deadline = now_s() + sock_timeout(s);
    int to = 0, ce = 0;
    BxFrame f;
    int r = recv_frame_raw(s, &f, deadline, &to, &ce, err, cap);
    if (r == 0) {
        if (ce) set_err(err, cap, "client closed the connection before CONNECT");
        else set_err(err, cap, "net.accept: timed out waiting for CONNECT packet");
        return 0;
    }
    if (r < 0) return 0;
    if (f.type != BX_NET_CONNECT) {
        set_err(err, cap, "net.accept: expected CONNECT packet, got %s",
                bx_net_type_name(f.type));
        return 0;
    }
    if (f.length < 2 || f.length > 2u + 16u * 4u) {
        set_err(err, cap, "net.accept: malformed CONNECT packet");
        return 0;
    }
    unsigned flags = f.payload[0];
    unsigned count = f.payload[1];
    if (f.length != 2u + count * 4u) {
        set_err(err, cap, "net.accept: malformed CONNECT size list");
        return 0;
    }
    if (flags & ~1u) {
        set_err(err, cap, "net.accept: unknown CONNECT flags 0x%x", flags);
        return 0;
    }
    s->recv_started = 1;
    s->recv_expected = f.next_tag;

    uint32_t chosen = 0;
    if (flags & 1u) {
        /* FORCE: exactly one size; accept verbatim or refuse (no fallback). */
        uint32_t want = get32(f.payload + 2);
        if (!net_is_standard_size(want)) {
            char scratch[64];
            send_error_frame(s, BX_NET_ERR_SIZE_MISMATCH, scratch, sizeof(scratch));
            set_err(err, cap,
                    "net.accept: peer forced chunk size %lu which this side cannot "
                    "support (SIZE_MISMATCH)",
                    (unsigned long)want);
            return 0;
        }
        chosen = want;
    } else {
        uint32_t list[16];
        if (count == 0 || count > 16) {
            char scratch[64];
            send_error_frame(s, BX_NET_ERR_CAPACITY_MISMATCH, scratch, sizeof(scratch));
            set_err(err, cap, "net.accept: empty chunk size list (CAPACITY_MISMATCH)");
            return 0;
        }
        for (unsigned i = 0; i < count; i++) list[i] = get32(f.payload + 2 + i * 4u);
        int found = bx_net_negotiate(list, (int)count, k_std_sizes, k_std_count, &chosen);
        if (!found) {
            char scratch[64];
            send_error_frame(s, BX_NET_ERR_CAPACITY_MISMATCH, scratch, sizeof(scratch));
            set_err(err, cap,
                    "net.accept: no common chunk size with peer (CAPACITY_MISMATCH)");
            return 0;
        }
    }
    if (chosen < BX_NET_MIN_CHUNK || chosen > BX_NET_MAX_CHUNK) {
        set_err(err, cap, "net.accept: negotiated chunk size %lu out of range",
                (unsigned long)chosen);
        return 0;
    }
    if (!send_u32(s, BX_NET_CONNECT_OK, chosen, 0, err, cap)) return 0;
    s->chunk = chosen;
    s->state = ST_CONNECTED;
    *out = handle_of(s);
    return 1;
}

int bx_net_accept(int sock, int *out, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.accept: invalid socket handle %d", sock); return 0; }
    if (s->state != ST_LISTENING) {
        set_err(err, cap, "net.accept: socket is not listening");
        return 0;
    }
    double deadline = now_s() + sock_timeout(s);
    int fd = -1;
    for (;;) {
        if (net_stopped()) {
            set_err(err, cap, "net.accept: time budget exhausted");
            return 0;
        }
        fd = accept4(s->fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd >= 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            double remain = deadline - now_s();
            if (remain <= 0.0) {
                set_err(err, cap, "net.accept: timed out waiting for a connection");
                return 0;
            }
            if (wait_fd(s->fd, POLLIN, remain) == 0) {
                set_err(err, cap, "net.accept: timed out waiting for a connection");
                return 0;
            }
            continue;
        }
        set_err(err, cap, "net.accept: %s", strerror(errno));
        return 0;
    }
    if (set_nonblock(fd) < 0) {
        set_err(err, cap, "net.accept: cannot configure socket: %s", strerror(errno));
        close(fd);
        return 0;
    }
    BxNetSock *c = sock_alloc(fd, ST_CONNECTING);
    if (!c) {
        close(fd);
        set_err(err, cap, "net.accept: too many open network handles (limit %d)",
                BX_NET_MAX_HANDLES);
        return 0;
    }
    /* The accepted socket should not inherit the listener's special timeout
       of 0 meaning "non-blocking": keep the defaults. */
    c->timeout = s->timeout > 0.0 ? s->timeout : BX_NET_DEFAULT_TIMEOUT;
    char herr[256];
    herr[0] = '\0';
    if (!accept_handshake(c, out, herr, sizeof(herr))) {
        sock_free(c);
        set_err(err, cap, "%s", herr[0] ? herr : "net.accept: handshake failed");
        return 0;
    }
    return 1;
}

int bx_net_connect(const char *host, int port, int force_size, int *out,
                   char *err, size_t cap) {
    if (!host || !host[0]) {
        set_err(err, cap, "net.connect: host must not be empty");
        return 0;
    }
    if (port < 1 || port > 65535) {
        set_err(err, cap, "net.connect: port %d out of range (1..65535)", port);
        return 0;
    }
    if (force_size != 0 &&
        (force_size < (int)BX_NET_MIN_CHUNK || force_size > (int)BX_NET_MAX_CHUNK)) {
        set_err(err, cap, "net.connect: forced chunk size %d out of range (512..65536)",
                force_size);
        return 0;
    }
    /* A forced size must be one of the standard sizes this side supports.
       It is validated here, at connect time, instead of letting the peer
       refuse the FORCE later and surfacing SIZE_MISMATCH at the first
       send/recv/flush. */
    if (force_size != 0 && !net_is_standard_size((uint32_t)force_size)) {
        set_err(err, cap,
                "net.connect: forced chunk size %d is not a supported standard size "
                "(512, 1024, 4096, 16384, 65536) (SIZE_MISMATCH)", force_size);
        return 0;
    }

    /* N1: numeric hosts (127.0.0.1, ::1, ...) skip the resolver entirely so
       the whole connect is bounded by the socket timeout and the instance
       time budget.  Only a hostname goes through getaddrinfo(), a blocking
       libc call that cannot be interrupted portably: resolving a hostname is
       therefore not bounded by the time budget, while the socket connect and
       every wait after it are. */
    struct sockaddr_storage num_addr;
    socklen_t num_len = 0;
    struct sockaddr_in sin4;
    memset(&sin4, 0, sizeof(sin4));
    sin4.sin_family = AF_INET;
    sin4.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sin4.sin_addr) == 1) {
        memcpy(&num_addr, &sin4, sizeof(sin4));
        num_len = sizeof(sin4);
    } else {
        struct sockaddr_in6 sin6;
        memset(&sin6, 0, sizeof(sin6));
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET6, host, &sin6.sin6_addr) == 1) {
            memcpy(&num_addr, &sin6, sizeof(sin6));
            num_len = sizeof(sin6);
        }
    }
    struct addrinfo num_ai, hints, *res = NULL;
    memset(&num_ai, 0, sizeof(num_ai));
    if (num_len > 0) {
        num_ai.ai_family = num_addr.ss_family;
        num_ai.ai_socktype = SOCK_STREAM;
        num_ai.ai_addr = (struct sockaddr *)&num_addr;
        num_ai.ai_addrlen = num_len;
        res = &num_ai;
    } else {
        char portbuf[16];
        snprintf(portbuf, sizeof(portbuf), "%d", port);
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICSERV;
        int gai = getaddrinfo(host, portbuf, &hints, &res);
        if (gai != 0 || !res) {
            set_err(err, cap, "net.connect: cannot resolve '%s': %s",
                    host, gai_strerror(gai));
            return 0;
        }
    }

    int fd = -1, saved = 0;
    double deadline = now_s() + BX_NET_DEFAULT_TIMEOUT;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (net_stopped()) { saved = ETIMEDOUT; break; }
        int f = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (f < 0) { saved = errno; continue; }
        if (set_nonblock(f) < 0) { saved = errno; close(f); continue; }
        int cr = connect(f, ai->ai_addr, ai->ai_addrlen);
        if (cr != 0 && errno == EINPROGRESS) {
            double remain = deadline - now_s();
            if (remain > 0.0 && wait_fd(f, POLLOUT, remain) == 1) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                if (getsockopt(f, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0)
                    cr = 0;
                else { saved = soerr ? soerr : errno; cr = -1; }
            } else {
                saved = ETIMEDOUT;
                cr = -1;
            }
        } else if (cr != 0) {
            saved = errno;
        }
        if (cr == 0) { fd = f; break; }
        if (cr != 0 && saved == 0) saved = errno;
        close(f);
    }
    if (res != &num_ai) freeaddrinfo(res);
    if (fd < 0) {
        set_err(err, cap, "net.connect: cannot connect to %s:%d: %s",
                host, port, strerror(saved ? saved : ECONNREFUSED));
        return 0;
    }

    BxNetSock *s = sock_alloc(fd, ST_CONNECTING);
    if (!s) {
        close(fd);
        set_err(err, cap, "net.connect: too many open network handles (limit %d)",
                BX_NET_MAX_HANDLES);
        return 0;
    }

    /* CONNECT payload: [flags:1][count:1][size:4]... */
    unsigned char pl[2 + 16 * 4];
    uint32_t pl_len;
    if (force_size != 0) {
        pl[0] = 1; /* FORCE */
        pl[1] = 1;
        put32(pl + 2, (uint32_t)force_size);
        pl_len = 6;
    } else {
        pl[0] = 0;
        pl[1] = (unsigned char)k_std_count;
        for (int i = 0; i < k_std_count; i++) put32(pl + 2 + i * 4, k_std_sizes[i]);
        pl_len = 2u + (uint32_t)k_std_count * 4u;
    }
    char herr[256];
    herr[0] = '\0';
    if (!send_seq(s, BX_NET_CONNECT, pl, pl_len, 1, NULL, herr, sizeof(herr))) {
        sock_free(s);
        set_err(err, cap, "net.connect: %s", herr[0] ? herr : "cannot send CONNECT");
        return 0;
    }
    *out = handle_of(s);
    return 1;
}

/* ── data path ───────────────────────────────────────────────────────────── */

int bx_net_send(int sock, const char *data, size_t len, size_t *queued,
                char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.send: invalid socket handle %d", sock); return 0; }
    if (!data && len > 0) { set_err(err, cap, "net.send: missing data"); return 0; }
    if (s->state == ST_EOF || s->peer_eof) {
        set_err(err, cap, "net.send: peer has closed the connection");
        return 0;
    }
    if (s->state != ST_CONNECTED && s->state != ST_CONNECTING) {
        set_err(err, cap, "net.send: socket is not connected");
        return 0;
    }

    if (!ensure_ready(s, err, cap)) return 0;

    uint32_t chunk = s->chunk;
    if (chunk < BX_NET_MIN_CHUNK || chunk > BX_NET_MAX_CHUNK) chunk = BX_NET_MIN_CHUNK;

    if (s->legacy) {
        size_t off = 0;
        while (off < len) {
            size_t n = len - off;
            if (n > chunk) n = chunk;
            if (!send_seq(s, BX_NET_DATA, data + off, (uint32_t)n, 1, NULL, err, cap))
                return 0;
            off += n;
        }
        if (queued) *queued = off;
        /* Best effort: pick up ACKs the peer already sent so the retransmit
           queue stays bounded during long streams. */
        if (s->timeout > 0.0 && s->pending_count >= 128) {
            for (int peeks = 0; peeks < 64; peeks++) {
                struct pollfd pf;
                pf.fd = s->fd;
                pf.events = POLLIN;
                pf.revents = 0;
                if (poll(&pf, 1, 0) <= 0 || !(pf.revents & POLLIN)) break;
                int to = 0, ce = 0, prog = 0;
                char scratch[64];
                double deadline = now_s();
                int pr = pump_once(s, 0, deadline, &to, &ce, &prog, scratch, sizeof(scratch));
                if (pr != 0 || ce || !prog) break;
            }
            if (err && cap) err[0] = '\0';
        }
        return 1;
    }

    /* Normal path: queue packages into the open outbound transfer.  No
       per-package ACK is awaited; net.flush() closes the transfer with
       DONE + PACKAGE_LIST and drives recovery. */
    if (s->out.active && s->out.is_file) {
        set_err(err, cap, "net.send: a file transfer is open on this socket; call net.flush() first");
        return 0;
    }
    if (len == 0) { if (queued) *queued = 0; return 1; }
    if (!s->out.active && !out_begin(s, 0, err, cap)) return 0;
    uint32_t dmax = chunk - BX_NET_PKG_HDR;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > dmax) n = dmax;
        if (!out_add_package(s, (const unsigned char *)data + off, (uint32_t)n, err, cap))
            return 0;
        off += n;
    }
    if (queued) *queued = off;
    return 1;
}

/* Flush body shared by net.flush() and by net.close()'s auto-flush fallback:
   close the open transfer with DONE + PACKAGE_LIST (or FILE_END + list),
   answer MISSING_LIST requests, and wait (bounded by the retry/timeout rules)
   for the final TRANSFER_OK / FILE_END_OK confirmation. */
static int net_flush_impl(BxNetSock *s, char *err, size_t cap) {
    if (s->state == ST_EOF || s->peer_eof) {
        if (s->pending_count == 0 && !s->out.active) return 1;
        set_err(err, cap, "net.flush: peer has closed the connection");
        return 0;
    }
    if (s->state != ST_CONNECTED && s->state != ST_CONNECTING) {
        set_err(err, cap, "net.flush: socket is not connected");
        return 0;
    }
    if (!ensure_ready(s, err, cap)) return 0;

    int retries = 0;
    /* N2: one absolute deadline bounds each drain loop; the retry counter is
       no longer reset by progress frames, so total resends stay bounded. */
    double tmo = sock_timeout(s);
    double abs_dl = net_loop_abs_deadline(tmo);
    if (!s->legacy) {
        /* Package ACK flush: close the transfer with DONE + PACKAGE_LIST (or
           FILE_END + list), answer MISSING_LIST requests, and wait for the
           final TRANSFER_OK / FILE_END_OK confirmation. */
        if (s->out.active && !s->out.done_sent) {
            if (!out_send_done_and_list(s, err, cap)) return 0;
        }
        while (s->out.active) {
            if (net_stopped()) return 0;
            double now = now_s();
            if (abs_dl > 0.0 && now >= abs_dl)
                return force_timeout_close(s, err, cap);
            double deadline = net_loop_slice(now, tmo, abs_dl);
            int to = 0, ce = 0, prog = 0;
            int r = pump_once(s, 2, deadline, &to, &ce, &prog, err, cap);
            if (r < 0) return 0;
            if (!s->out.active) break;
            if (ce || r == 1) {
                set_err(err, cap, "peer closed the connection while waiting for transfer confirmation");
                return 0;
            }
            if (prog) continue;
            /* Timeout: re-send DONE/FILE_END + the full list (the receiver's
               tombstone answers a duplicate DONE with TRANSFER_OK again). */
            if (++retries > BX_NET_MAX_RETRIES)
                return force_timeout_close(s, err, cap);
            if (!out_send_done_and_list(s, err, cap)) return 0;
        }
    }
    /* Drain remaining pending control frames (CONNECT, PING heartbeat, or
       legacy DATA/FILE_START/FILE_END) exactly as before. */
    retries = 0;
    /* N2: same absolute bound and non-resetting retry counter as above. */
    tmo = sock_timeout(s);
    abs_dl = net_loop_abs_deadline(tmo);
    while (s->pending_count > 0) {
        if (net_stopped()) return 0;
        double now = now_s();
        if (abs_dl > 0.0 && now >= abs_dl)
            return force_timeout_close(s, err, cap);
        double deadline = net_loop_slice(now, tmo, abs_dl);
        int to = 0, ce = 0, prog = 0;
        int r = pump_once(s, 2, deadline, &to, &ce, &prog, err, cap);
        if (r < 0) return 0;
        if (s->pending_count == 0) break;
        if (r == 0 && ce) {
            set_err(err, cap, "peer closed the connection while waiting for ACK");
            return 0;
        }
        if (r == 1) {
            set_err(err, cap, "peer closed the connection while waiting for ACK");
            return 0;
        }
        if (prog) continue;
        /* timeout with frames still unacknowledged: resend the same tags */
        if (++retries > BX_NET_MAX_RETRIES)
            return force_timeout_close(s, err, cap);
        if (!pending_resend(s, err, cap)) return 0;
    }
    return 1;
}

int bx_net_flush(int sock, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.flush: invalid socket handle %d", sock); return 0; }
    return net_flush_impl(s, err, cap);
}

/* Next heartbeat deadline for an idle connected socket (0 = none). */
static double hb_due_at(const BxNetSock *s) {
    if (s->heartbeat <= 0.0 || s->state != ST_CONNECTED) return 0.0;
    if (s->ping_outstanding) {
        double step = sock_timeout(s);
        if (step <= 0.0) step = 0.05;
        return s->ping_sent_at + step;
    }
    double last = s->last_rx > s->last_tx ? s->last_rx : s->last_tx;
    return last + s->heartbeat;
}

/* Heartbeat housekeeping for an idle connected socket.
   Returns 1 = keep waiting, 0 = heartbeat inactive, -1 = retries exhausted
   (socket force-closed, err set). */
static int hb_step(BxNetSock *s, double now, char *err, size_t cap) {
    if (s->heartbeat <= 0.0 || s->state != ST_CONNECTED) return 0;
    double step = sock_timeout(s);
    if (step <= 0.0) step = 0.05;
    if (!s->ping_outstanding) {
        double last = s->last_rx > s->last_tx ? s->last_rx : s->last_tx;
        if (now - last < s->heartbeat) return 1; /* not due yet */
        unsigned char pl[4];
        uint32_t id = s->send_tag;
        put32(pl, id);
        uint32_t tag = 0;
        if (!send_seq(s, BX_NET_PING, pl, 4, 1, &tag, err, cap)) return -1;
        s->ping_outstanding = 1;
        s->ping_tag = tag;
        s->ping_sent_at = now;
        s->retries = 0;
        return 1;
    }
    if (now - s->ping_sent_at < step) return 1;
    if (++s->retries > BX_NET_MAX_RETRIES) {
        /* returns 0 (failure) — convert to hb_step's -1 = socket was closed */
        force_timeout_close(s, err, cap);
        return -1;
    }
    if (!pending_resend(s, err, cap)) return -1;
    s->ping_sent_at = now;
    return 1;
}

int bx_net_recv(int sock, size_t max_bytes, char **out, size_t *outlen,
                int *eof, int *timedout, char *err, size_t cap) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (eof) *eof = 0;
    if (timedout) *timedout = 0;
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.recv: invalid socket handle %d", sock); return 0; }
    if (max_bytes < 1) {
        set_err(err, cap, "net.recv: max_bytes must be at least 1");
        return 0;
    }
    if (max_bytes > BX_NET_MAX_RX_BUFFER) max_bytes = BX_NET_MAX_RX_BUFFER;
    if (s->state != ST_CONNECTED && s->state != ST_CONNECTING &&
        s->state != ST_EOF) {
        set_err(err, cap, "net.recv: socket is not connected");
        return 0;
    }
    if (!ensure_ready(s, err, cap)) return 0;

    double user_deadline = now_s() + sock_timeout(s);
    for (;;) {
        if (s->rxlen > 0) break;
        if (s->state == ST_EOF || s->peer_eof) {
            if (eof) *eof = 1;
            return 1;
        }
        double now = now_s();
        double dl = user_deadline;
        double hbd = hb_due_at(s);
        if (hbd > 0.0 && hbd < dl) dl = hbd;

        if (dl <= now) {
            if (hbd > 0.0 && hbd <= now) {
                int hr = hb_step(s, now, err, cap);
                if (hr < 0) return 0;               /* forced close, handle freed */
                if (now < user_deadline) continue;  /* keep waiting for the reply */
            }
            if (now >= user_deadline) {
                /* Nothing arrived within the caller's timeout.  Retransmit any
                   unacknowledged DATA (same tags); force-close after retries. */
                if (s->pending_count > 0 && !s->ping_outstanding) {
                    if (++s->retries > BX_NET_MAX_RETRIES)
                        return force_timeout_close(s, err, cap);
                    if (!pending_resend(s, err, cap)) return 0;
                }
                if (timedout) *timedout = 1;
                return 1;
            }
        }

        int to = 0, ce = 0, prog = 0;
        int r = pump_once(s, 0, dl > now ? dl : now, &to, &ce, &prog, err, cap);
        if (r < 0) return 0;
        if (s->rxlen > 0) break;
        if (s->peer_eof || s->state == ST_EOF) {
            if (eof) *eof = 1;
            return 1;
        }
        if (ce) { if (eof) *eof = 1; return 1; }
        if (prog) continue;
        /* timed out on this pump: loop; the deadline logic above decides
           between heartbeat action, user timeout, and another pump. */
        if (now_s() >= user_deadline && hb_due_at(s) <= now_s()) {
            if (s->pending_count > 0 && !s->ping_outstanding) {
                if (++s->retries > BX_NET_MAX_RETRIES)
                    return force_timeout_close(s, err, cap);
                if (!pending_resend(s, err, cap)) return 0;
            }
            if (timedout) *timedout = 1;
            return 1;
        }
    }

    size_t n = s->rxlen < max_bytes ? s->rxlen : max_bytes;
    /* bx_ block: the VM hands this buffer to val_str_take(), which releases
       it with bx_free(). */
    char *buf = (char *)bx_malloc(n + 1);
    if (!buf) { set_err(err, cap, "out of memory"); return 0; }
    memcpy(buf, s->rxbuf + s->rxoff, n);
    buf[n] = '\0';
    s->rxoff += n;
    s->rxlen -= n;
    if (s->rxlen == 0) s->rxoff = 0;
    if (out) *out = buf; else bx_free(buf);
    if (outlen) *outlen = n;
    /* Pick up control frames that are already buffered (DONE, PACKAGE_LIST,
       MISSING_LIST, PKG_ACK, PING, ...) so the peer's net.flush() does not sit
       waiting for a confirmation until our next net.recv().  Stop as soon as
       more user data arrives: that stays buffered for the next call. */
    for (int k = 0; k < 128; k++) {
        size_t before = s->rxlen;
        int cto = 0, cce = 0, cprog = 0;
        char scratch[128];
        int pr = pump_once(s, 3, now_s(), &cto, &cce, &cprog, scratch, sizeof(scratch));
        if (pr != 0 || cce || !cprog) break;
        if (s->rxlen > before) break;
    }
    return 1;
}

/* ── file transfer ───────────────────────────────────────────────────────── */

/* Body of net.send_file: sends FILE_START and the file content once `fp` is
   open and checked by bx_net_send_file() (the caller closes fp afterwards).
   The read buffer and the per-socket package buffers are counted allocations
   (bx_malloc family), so a memory-limit abort (E901) can fire inside
   out_add_package() / send_seq() while buf and fp are held.  The guard frees
   the buffer and closes fp, then re-raises the same error.  D7. */
static int send_file_body(BxNetSock *s, FILE *fp, unsigned long long fsz,
                          const char *base, size_t nlen, const char *path,
                          unsigned long long *bytes, char *err, size_t cap) {
    unsigned char *volatile buf = NULL;
    ErrorGuard cg;
    error_guard_push(&cg);
    if (setjmp(cg.jmp) != 0) {
        bx_free(buf);
        fclose(fp);
        error_guard_pop(&cg);
        error_rethrow();
    }
    int rc = 1;
    if (!s->legacy && s->out.active) {
        set_err(err, cap, "net.send_file: a transfer is already open; call net.flush() first");
        rc = 0; goto out;
    }
    /* FILE_START payload: [name_len:2][name][file_size:8] */
    unsigned char pl[10 + BX_NET_MAX_NAME];
    put16(pl, (uint16_t)nlen);
    memcpy(pl + 2, base, nlen);
    put64(pl + 2 + nlen, (uint64_t)fsz);
    if (!send_seq(s, BX_NET_FILE_START, pl, (uint32_t)(10 + nlen), 1, NULL, err, cap)) {
        rc = 0; goto out;
    }

    uint32_t chunk = s->chunk;
    if (chunk < BX_NET_MIN_CHUNK || chunk > BX_NET_MAX_CHUNK) chunk = BX_NET_MIN_CHUNK;
    if (!s->legacy) {
        /* Normal path: the file body travels as PACKAGE frames in an outbound
           file transfer; FILE_END + PACKAGE_LIST are sent by net.flush(). */
        if (s->out.active) {
            set_err(err, cap, "net.send_file: a transfer is already open; call net.flush() first");
            rc = 0; goto out;
        }
        if (!out_begin(s, 1, err, cap)) { rc = 0; goto out; }
        s->out.file_bytes = (uint64_t)fsz;
        uint32_t dmax = chunk - BX_NET_PKG_HDR;
        buf = (unsigned char *)bx_malloc(dmax);
        if (!buf) { set_err(err, cap, "out of memory"); rc = 0; goto out; }
        unsigned long long total = 0;
        for (;;) {
            size_t n = fread(buf, 1, dmax, fp);
            if (n == 0) {
                if (ferror(fp)) {
                    set_err(err, cap, "net.send_file: read error on '%s'", path);
                    rc = 0; goto out;
                }
                break;
            }
            if (!out_add_package(s, buf, (uint32_t)n, err, cap)) { rc = 0; goto out; }
            total += n;
            if (total > BX_NET_MAX_FILE_BYTES) {
                set_err(err, cap, "net.send_file: file grew past the %llu byte limit",
                        (unsigned long long)BX_NET_MAX_FILE_BYTES);
                rc = 0; goto out;
            }
        }
        if (bytes) *bytes = total;
        goto out;
    }

    /* Legacy path (compatibility tests only): per-frame DATA + DATA_ACK. */
    buf = (unsigned char *)bx_malloc(chunk);
    if (!buf) { set_err(err, cap, "out of memory"); rc = 0; goto out; }
    unsigned long long total = 0;
    for (;;) {
        size_t n = fread(buf, 1, chunk, fp);
        if (n == 0) {
            if (ferror(fp)) {
                set_err(err, cap, "net.send_file: read error on '%s'", path);
                rc = 0; goto out;
            }
            break;
        }
        if (!send_seq(s, BX_NET_DATA, buf, (uint32_t)n, 1, NULL, err, cap)) { rc = 0; goto out; }
        total += n;
        if (total > BX_NET_MAX_FILE_BYTES) {
            set_err(err, cap, "net.send_file: file grew past the %llu byte limit",
                    (unsigned long long)BX_NET_MAX_FILE_BYTES);
            rc = 0; goto out;
        }
    }

    /* FILE_END payload: [byte_count:8] */
    unsigned char endp[8];
    put64(endp, (uint64_t)total);
    if (!send_seq(s, BX_NET_FILE_END, endp, 8, 1, NULL, err, cap)) { rc = 0; goto out; }
    if (bytes) *bytes = total;
out:
    bx_free(buf);
    error_guard_pop(&cg);
    return rc;
}
int bx_net_send_file(int sock, const char *path, unsigned long long *bytes,
                     char *err, size_t cap) {
    if (bytes) *bytes = 0;
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.send_file: invalid socket handle %d", sock); return 0; }
    if (!path || !path[0]) { set_err(err, cap, "net.send_file: missing path"); return 0; }
    if (s->state == ST_EOF || s->peer_eof) {
        set_err(err, cap, "net.send_file: peer has closed the connection");
        return 0;
    }
    if (s->state != ST_CONNECTED && s->state != ST_CONNECTING) {
        set_err(err, cap, "net.send_file: socket is not connected");
        return 0;
    }
    if (!ensure_ready(s, err, cap)) return 0;

    FILE *fp = fopen(path, "rb");
    if (fp) fcntl(fileno(fp), F_SETFD, FD_CLOEXEC);
    if (!fp) {
        set_err(err, cap, "net.send_file: cannot open '%s': %s", path, strerror(errno));
        return 0;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        set_err(err, cap, "net.send_file: cannot seek '%s': %s", path, strerror(errno));
        fclose(fp);
        return 0;
    }
    long fsz = ftell(fp);
    if (fsz < 0) {
        set_err(err, cap, "net.send_file: cannot size '%s': %s", path, strerror(errno));
        fclose(fp);
        return 0;
    }
    rewind(fp);
    if ((unsigned long long)fsz > BX_NET_MAX_FILE_BYTES) {
        set_err(err, cap, "net.send_file: file is larger than the %llu byte limit",
                (unsigned long long)BX_NET_MAX_FILE_BYTES);
        fclose(fp);
        return 0;
    }

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t nlen = strlen(base);
    if (nlen > BX_NET_MAX_NAME) nlen = BX_NET_MAX_NAME;

    int ok = send_file_body(s, fp, (unsigned long long)fsz, base, nlen, path,
                            bytes, err, cap);
    fclose(fp);
    return ok;
}

/* True when a message sent before the file is still pending: bytes in rxbuf
   that net.recv() has not returned yet, or a data transfer with received
   packages that have not been handed to the application (a gap).  A transfer
   whose packages were all delivered to rxbuf and consumed is only waiting
   for its DONE / PACKAGE_LIST / TRANSFER_OK bookkeeping; recv_file() may pump
   that before accepting the file. */
static int recv_file_unread_data(const BxNetSock *s) {
    if (s->rxlen > 0) return 1;
    if (s->in.active && !s->in.is_file && s->in.nrecv > s->in.next_deliver)
        return 1;
    return 0;
}

/* N4: abandon an inbound file transfer after an error or timeout.  Closes
   the destination file (bytes already written remain on disk for the caller
   to inspect) and drops the receive-side file-transfer state so a later
   recv_file() is not rejected with "a file transfer is already in progress".
   A FILE_* frame held in uf_pending for the next call and the completed
   transfer tombstone are left untouched. */
static void recv_file_abort(BxNetSock *s) {
    if (s->file_fp) { fclose(s->file_fp); s->file_fp = NULL; }
    s->file_active = 0;
    s->file_announced = 0;
    s->file_end_seen = 0;
    s->in_expect_file = 0;
    s->file_expected = 0;
    s->file_total = 0;
    s->file_end_announced = 0;
    s->in_file_completed = 0;
    if (s->in.active && s->in.is_file) in_clear(s);
}

int bx_net_recv_file(int sock, const char *path, char *name, size_t name_cap,
                     unsigned long long *bytes, char *err, size_t cap) {
    if (bytes) *bytes = 0;
    if (name && name_cap) name[0] = '\0';
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.recv_file: invalid socket handle %d", sock); return 0; }
    if (!path || !path[0]) { set_err(err, cap, "net.recv_file: missing path"); return 0; }
    if (s->state != ST_CONNECTED && s->state != ST_CONNECTING) {
        set_err(err, cap, "net.recv_file: socket is not connected");
        return 0;
    }
    if (!ensure_ready(s, err, cap)) return 0;
    if (s->file_active) {
        set_err(err, cap, "net.recv_file: a file transfer is already in progress");
        return 0;
    }
    /* A message sent before the file must be consumed with net.recv() first;
       the file transfer may not overtake unread data. */
    if (recv_file_unread_data(s)) {
        set_err(err, cap, "net.recv_file: unread data pending; call net.recv() first");
        return 0;
    }
    s->in_file_completed = 0;
    s->file_end_seen = 0;

    double deadline = now_s() + (sock_timeout(s) > 0.0 ? sock_timeout(s) : 1.0);
    for (;;) {
        if (s->in_file_completed) {
            if (bytes) *bytes = s->file_total;
            return 1;
        }
        if (now_s() >= deadline) {
            set_err(err, cap, "net.recv_file: timed out waiting for file data");
            recv_file_abort(s);
            return 0;
        }
        int to = 0, ce = 0, prog = 0;
        int r;
        if (s->uf_pending) {
            /* A FILE_* frame consumed on an earlier call: the caller had
               unread data to drain with net.recv() first. */
            r = 1;
        } else {
            if (now_s() >= deadline) {
                set_err(err, cap, "net.recv_file: timed out waiting for file data");
                recv_file_abort(s);
                return 0;
            }
            r = pump_once(s, 1, deadline, &to, &ce, &prog, err, cap);
            if (r < 0) { recv_file_abort(s); return 0; }
        }
        /* Data that arrived while waiting (a message sent before the file)
           was buffered by the pump; refuse to overtake it and leave it for
           net.recv().  A FILE_* frame already read stays pending for the next
           call.  No error frame is sent: the connection stays usable. */
        if (recv_file_unread_data(s)) {
            if (r == 1) s->uf_pending = 1;
            set_err(err, cap, "net.recv_file: unread data pending; call net.recv() first");
            recv_file_abort(s);
            return 0;
        }
        if (r == 1) {
            s->uf_pending = 0;
            deadline = now_s() + (sock_timeout(s) > 0.0 ? sock_timeout(s) : 1.0);
            if (s->uf_type == BX_NET_FILE_START) {
                unsigned char *p = s->uf;
                uint32_t flen = s->uf_len;
                if (flen < 10) {
                    set_err(err, cap, "net.recv_file: malformed FILE_START packet");
                    recv_file_abort(s);
                    return 0;
                }
                size_t nlen = get16(p);
                if (nlen > BX_NET_MAX_NAME || flen != 10 + nlen) {
                    set_err(err, cap, "net.recv_file: malformed FILE_START name");
                    recv_file_abort(s);
                    return 0;
                }
                unsigned long long fsize = get64(p + 2 + nlen);
                if (fsize > BX_NET_MAX_FILE_BYTES) {
                    char scratch[64];
                    send_error_frame(s, BX_NET_ERR_CAPACITY_MISMATCH, scratch, sizeof(scratch));
                    set_err(err, cap,
                            "net.recv_file: peer announced %llu bytes, above the %llu limit "
                            "(CAPACITY_MISMATCH)",
                            fsize, (unsigned long long)BX_NET_MAX_FILE_BYTES);
                    recv_file_abort(s);
                    return 0;
                }
                if (name && name_cap) {
                    size_t cp = nlen < name_cap - 1 ? nlen : name_cap - 1;
                    memcpy(name, p + 2, cp);
                    name[cp] = '\0';
                }
                s->file_expected = fsize;
                s->file_total = 0;
                s->file_announced = 1;
                /* FILE_START_OK payload: the expected size (8 bytes) */
                unsigned char okp[8];
                put64(okp, (uint64_t)fsize);
                if (!send_now(s, BX_NET_FILE_START_OK, okp, 8, err, cap)) {
                    recv_file_abort(s);
                    return 0;
                }
                if (s->file_fp) { fclose(s->file_fp); s->file_fp = NULL; }
                s->file_fp = fopen(path, "wb");
                if (s->file_fp) fcntl(fileno(s->file_fp), F_SETFD, FD_CLOEXEC);
                if (!s->file_fp) {
                    set_err(err, cap, "net.recv_file: cannot open '%s' for writing: %s",
                            path, strerror(errno));
                    recv_file_abort(s);
                    return 0;
                }
                s->file_active = 1;
                s->file_end_seen = 0;
                s->in_expect_file = 1;
                continue;
            }
            if (s->uf_type == BX_NET_FILE_END) {
                if (!s->file_active || !s->file_fp) {
                    set_err(err, cap, "net.recv_file: FILE_END without an open transfer");
                    recv_file_abort(s);
                    return 0;
                }
                unsigned long long announced = s->uf_len >= 8 ? get64(s->uf) : 0;
                if (!s->legacy) {
                    /* Package mode: FILE_END only records the announced total;
                       the transfer completes when PACKAGE_LIST confirms every
                       package is present and the byte counts match. */
                    if (s->uf_len != 8) {
                        set_err(err, cap, "net.recv_file: malformed FILE_END packet");
                        recv_file_abort(s);
                        return 0;
                    }
                    s->file_end_announced = announced;
                    s->file_end_seen = 1;
                    if (s->in.active) {
                        s->in.file_done = 1;
                        s->in.file_end_bytes = announced;
                    } else if (announced == 0 && s->file_expected == 0) {
                        /* An empty file with no packages is completed by its
                           (empty) PACKAGE_LIST part, which carries the tid. */
                    }
                    if (!in_deliver_ready(s, err, cap)) {
                        recv_file_abort(s);
                        return 0;
                    }
                    if (s->in.active && s->in.have_total && s->in.list_done) {
                        int cr = in_try_complete(s, err, cap);
                        if (cr < 0) { recv_file_abort(s); return 0; }
                        if (cr == 1) continue;
                    }
                    continue;
                }
                int bad = (s->uf_len != 8) || (announced != s->file_expected) ||
                          (s->file_total != s->file_expected);
                fclose(s->file_fp);
                s->file_fp = NULL;
                s->file_active = 0;
                if (bad) {
                    char scratch[64];
                    send_error_frame(s, BX_NET_ERR_SIZE_MISMATCH, scratch, sizeof(scratch));
                    set_err(err, cap,
                            "net.recv_file: size mismatch (announced %llu, sent %llu, "
                            "received %llu) (SIZE_MISMATCH)",
                            s->file_expected, announced, s->file_total);
                    recv_file_abort(s);
                    return 0;
                }
                unsigned char okp[8];
                put64(okp, (uint64_t)s->file_total);
                if (!send_now(s, BX_NET_FILE_END_OK, okp, 8, err, cap)) {
                    recv_file_abort(s);
                    return 0;
                }
                if (bytes) *bytes = s->file_total;
                return 1;
            }
            set_err(err, cap, "net.recv_file: unexpected %s packet",
                    bx_net_type_name(s->uf_type));
            recv_file_abort(s);
            return 0;
        }
        if (to) {
            set_err(err, cap, "net.recv_file: timed out waiting for file data");
            recv_file_abort(s);
            return 0;
        }
        if (ce || s->peer_eof) {
            set_err(err, cap, "net.recv_file: peer closed the connection during transfer");
            recv_file_abort(s);
            return 0;
        }
    }
}

/* ── lifecycle ───────────────────────────────────────────────────────────── */

int bx_net_close(int sock, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.close: invalid socket handle %d", sock); return 0; }
    /* Safety net: a transfer still pending/unconfirmed is flushed first, with
       the same bounded retry/timeout rules as a manual net.flush().  If it
       cannot be confirmed, the socket is still released (no leaked retained
       package memory) and the failure is reported to the caller. */
    if (s->out.active || (s->legacy && s->pending_count > 0)) {
        char ferr[256];
        ferr[0] = '\0';
        if (!net_flush_impl(s, ferr, sizeof(ferr))) {
            set_err(err, cap, "net.close: auto-flush failed: %s", ferr[0] ? ferr : "unknown error");
            sock_free(s);
            return 0;
        }
    }
    if (s->state == ST_CONNECTED && !s->peer_eof && s->fd >= 0) {
        char scratch[64];
        if (send_now(s, BX_NET_DISCONNECT, NULL, 0, scratch, sizeof(scratch))) {
            double deadline = now_s() + sock_timeout(s);
            for (;;) {
                if (s->peer_eof || s->state == ST_EOF) break;
                if (net_stopped()) break;
                double remain = deadline - now_s();
                if (remain <= 0.0) break; /* no DISCONNECT_OK in time: force-close locally */
                int to = 0, ce = 0, prog = 0;
                int r = pump_once(s, 2, deadline, &to, &ce, &prog, scratch, sizeof(scratch));
                if (r != 0) break;      /* DISCONNECT_OK, EOF, or error */
                if (!prog) break;       /* timed out */
            }
        }
    }
    sock_free(s);
    return 1;
}

int bx_net_settimeout(int sock, double seconds, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.settimeout: invalid socket handle %d", sock); return 0; }
    if (!(seconds >= 0.0) || seconds > 3600.0) {
        set_err(err, cap, "net.settimeout: seconds must be between 0 and 3600");
        return 0;
    }
    s->timeout = seconds;
    return 1;
}

int bx_net_setheartbeat(int sock, double seconds, char *err, size_t cap) {
    BxNetSock *s = sock_at(sock);
    if (!s) { set_err(err, cap, "net.setheartbeat: invalid socket handle %d", sock); return 0; }
    if (!(seconds >= 0.0) || seconds > 3600.0) {
        set_err(err, cap, "net.setheartbeat: seconds must be between 0 and 3600");
        return 0;
    }
    s->heartbeat = seconds;
    return 1;
}

uint32_t bx_net_chunk(int sock) {
    BxNetSock *s = sock_at(sock);
    if (!s || (s->state != ST_CONNECTED && s->state != ST_EOF)) return 0;
    return s->chunk;
}

/* ── test hooks / teardown ───────────────────────────────────────────────── */

void bx_net_test_drop(int sock, int count) {
    BxNetSock *s = sock_at(sock);
    if (s) s->test_drop = count > 0 ? count : 0;
}

void bx_net_test_dup(int sock, int count) {
    BxNetSock *s = sock_at(sock);
    if (s) s->test_dup = count > 0 ? count : 0;
}

void bx_net_test_legacy(int sock, int on) {
    BxNetSock *s = sock_at(sock);
    if (s) s->legacy = on ? 1 : 0;
}

int bx_net_test_fd(int sock) {
    BxNetSock *s = sock_at(sock);
    return s ? s->fd : -1;
}

int bx_net_test_raw(int sock, unsigned type, uint32_t tag, uint32_t next_tag,
                    uint32_t length, const void *payload, size_t payload_len) {
    BxNetSock *s = sock_at(sock);
    if (!s || s->fd < 0) return 0;
    unsigned char hdr[BX_NET_HEADER_BYTES];
    bx_net_header_write(hdr, type, tag, next_tag, length);
    double deadline = now_s() + BX_NET_DEFAULT_TIMEOUT;
    int to = 0, eno = 0;
    if (write_all(s->fd, hdr, BX_NET_HEADER_BYTES, deadline, &to, &eno) != 1) return 0;
    if (payload && payload_len > 0 &&
        write_all(s->fd, payload, payload_len, deadline, &to, &eno) != 1) return 0;
    return 1;
}

void bx_net_shutdown_all(void) {
    BxNetSock *t = net_table();
    if (!t) return;
    for (int i = 0; i < BX_NET_MAX_HANDLES; i++) {
        if (t[i].state != ST_FREE) sock_free(&t[i]);
    }
}

void bx_net_table_free(void *table) {
    BxNetSock *t = (BxNetSock *)table;
    if (!t) return;
    for (int i = 0; i < BX_NET_MAX_HANDLES; i++) {
        if (t[i].state != ST_FREE) sock_free(&t[i]);
    }
    bx_free(t);
}

#endif /* __linux__ */
