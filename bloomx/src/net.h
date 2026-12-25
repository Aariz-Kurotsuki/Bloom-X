/*
 * bloomx/net.h — TCP sockets with the BloomX framed packet layer.
 *
 * Design (see LANGUAGE.md "net.*" and REMAINING_GAPS.md Gap 5):
 *  - POSIX/Linux only (#ifdef __linux__); other platforms get clean
 *    "not supported" errors.  Raw TCP: no TLS/encryption, no UDP, no HTTP,
 *    blocking I/O only.
 *  - Every function returns 1 on success or 0 on failure with a message in
 *    err.  NOTHING in net.c longjmps: the VM handler turns a failure into a
 *    catchable error_runtime(), and memory is allocated with plain
 *    malloc/realloc so allocation failure is reported like any other error.
 *  - Sockets handed to BloomX code are small opaque integers (1..HANDLES)
 *    indexing an internal table, never raw file descriptors.  An invalid or
 *    closed handle is always a clean error, never an operation on fd 0/1/2.
 *  - Packet format: [type:1][tag:4][next_tag:4][length:4][payload:length],
 *    big-endian; length is capped at BX_NET_MAX_PAYLOAD (65536) no matter
 *    which code path produced it.
 */

#ifndef BX_NET_H
#define BX_NET_H

#include <stddef.h>
#include <stdint.h>

/* ── wire constants ─────────────────────────────────────────────────────── */
#define BX_NET_MAX_PAYLOAD     65536u  /* HARD CEILING — negotiation/FORCE cannot exceed */
#define BX_NET_TAG_BYTES       4u      /* tag and next_tag are 4-byte big-endian */
#define BX_NET_LEN_BYTES       4u      /* length is 4-byte big-endian */
#define BX_NET_HEADER_BYTES    (1u + BX_NET_TAG_BYTES + BX_NET_TAG_BYTES + BX_NET_LEN_BYTES) /* 13 */

#define BX_NET_MAX_HANDLES     256     /* max live socket handles (connection cap) */
#define BX_NET_DEFAULT_TIMEOUT 5.0     /* seconds; net.settimeout overrides */
#define BX_NET_DEFAULT_HEARTBEAT 5.0   /* seconds; net.setheartbeat overrides, 0 = off */
#define BX_NET_MAX_RETRIES     3       /* unanswered resends before forced disconnect */
#define BX_NET_MAX_RX_BUFFER   (1024u * 1024u)   /* buffered unread user bytes */
#define BX_NET_MAX_PENDING_BYTES (65u * 1024u * 1024u) /* unacked frame payloads (one max file) */
#define BX_NET_MAX_FILE_BYTES  (64ull * 1024ull * 1024ull) /* send_file / recv_file cap */
#define BX_NET_MAX_NAME        255u
#define BX_NET_MIN_CHUNK       512u    /* mandatory floor every build supports */
#define BX_NET_MAX_CHUNK       65536u  /* == BX_NET_MAX_PAYLOAD */

/* Package ACK layer (types 14..19).  A PACKAGE frame carries a 9-byte
   package header (letter 'P', transfer id, package id) followed by user
   bytes.  The frame payload ceiling stays 65536, so the data capacity of one
   package is chunk - 9 (503..65527 bytes).  Package lists are split into
   parts that always fit in one frame. */
#define BX_NET_PKG_HDR         9u
#define BX_NET_PL_HDR          15u     /* 'L' + tid:4 + part:2 + parts:2 + total:4 + count:2 */
#define BX_NET_ML_HDR          11u     /* 'M' + tid:4 + part:2 + parts:2 + count:2 */
#define BX_NET_PL_MAX_IDS      ((BX_NET_MAX_PAYLOAD - BX_NET_PL_HDR) / 4u) /* 16380 */
#define BX_NET_ML_MAX_IDS      ((BX_NET_MAX_PAYLOAD - BX_NET_ML_HDR) / 4u) /* 16381 */
#define BX_NET_MAX_PKGS        131072u /* 64 MiB at 512-byte chunks */
#define BX_NET_MAX_XFER_BYTES  (64ull * 1024ull * 1024ull)

/* Packet types (1 byte on the wire). */
enum {
    BX_NET_CONNECT = 1,
    BX_NET_CONNECT_OK = 2,
    BX_NET_PING = 3,
    BX_NET_PONG = 4,
    BX_NET_DATA = 5,
    BX_NET_DATA_ACK = 6,
    BX_NET_FILE_START = 7,
    BX_NET_FILE_START_OK = 8,
    BX_NET_FILE_END = 9,
    BX_NET_FILE_END_OK = 10,
    BX_NET_DISCONNECT = 11,
    BX_NET_DISCONNECT_OK = 12,
    BX_NET_ERROR = 13,
    /* Package ACK layer (numeric codes, unchanged header). */
    BX_NET_PACKAGE = 14,
    BX_NET_PACKAGE_LIST = 15,
    BX_NET_MISSING_LIST = 16,
    BX_NET_DONE = 17,
    BX_NET_TRANSFER_OK = 18,
    BX_NET_PKG_ACK = 19,
    BX_NET_TYPE_MAX = 19
};

/* ERROR reason codes (4-byte big-endian payload of an ERROR frame). */
enum {
    BX_NET_ERR_SIZE_MISMATCH = 1,
    BX_NET_ERR_TIMEOUT_FORCED_DISCONNECT = 2,
    BX_NET_ERR_CAPACITY_MISMATCH = 3,
    BX_NET_ERR_TAG_GAP = 4,
    BX_NET_ERR_PROTOCOL = 5,
    BX_NET_ERR_UNKNOWN_TRANSFER = 6,
    BX_NET_ERR_UNKNOWN_PACKAGE = 7,
    BX_NET_ERR_LIST_INVALID = 8,
    BX_NET_ERR_TRANSFER_TOO_LARGE = 9
};

/* Parsed view of one frame (payload points into the caller's buffer). */
typedef struct {
    unsigned        type;
    uint32_t        tag;
    uint32_t        next_tag;
    uint32_t        length;
    const unsigned char *payload;
} BxFrame;

/* ── framing (pure, attacker-reachable input; fuzzed by tools/fuzz_net.c) ── */

/* Write a 13-byte header into out (must hold BX_NET_HEADER_BYTES). */
size_t bx_net_header_write(unsigned char *out, unsigned type, uint32_t tag,
                           uint32_t next_tag, uint32_t length);
/* Parse a header.  Rejects unknown types and length > hard ceiling. */
int bx_net_header_parse(const unsigned char *buf, size_t len, BxFrame *out,
                        char *err, size_t err_cap);
/* Parse a complete frame: header + exactly length payload bytes. */
int bx_net_frame_parse(const unsigned char *buf, size_t len, BxFrame *out,
                       char *err, size_t err_cap);

/* Package ACK payload parsers (pure, attacker-reachable input; fuzzed by
   tools/fuzz_net.c).  Each returns 1 when the payload is well formed and
   fills the out fields; it never reads outside [pl, pl + len). */
int bx_net_parse_package(const unsigned char *pl, uint32_t len,
                         uint32_t *tid, uint32_t *pid,
                         const unsigned char **data, uint32_t *dlen);
int bx_net_parse_list_part(const unsigned char *pl, uint32_t len,
                           uint32_t *tid, uint32_t *part, uint32_t *parts,
                           uint32_t *total, uint32_t *count);
int bx_net_parse_missing_list(const unsigned char *pl, uint32_t len,
                              uint32_t *tid, uint32_t *part, uint32_t *parts,
                              uint32_t *count);
int bx_net_parse_done(const unsigned char *pl, uint32_t len,
                      uint32_t *flags, uint32_t *tid, uint32_t *total);
int bx_net_parse_xfer_ok(const unsigned char *pl, uint32_t len,
                         uint32_t *tid, uint32_t *total);

/* ── sockets ─────────────────────────────────────────────────────────────── */

/* net.tcp() — fresh unbound master socket handle in *out. */
int bx_net_open_tcp(int *out, char *err, size_t err_cap);
/* net.bind(host, port) / net.bind(sock, host, port).  host "" = INADDR_ANY. */
int bx_net_bind(int sock, const char *host, int port, char *err, size_t err_cap);
/* net.listen(sock, backlog) — marks the bound socket listening. */
int bx_net_listen(int sock, int backlog, char *err, size_t err_cap);
/* Actual bound/connected port, or -1 if unavailable. */
int bx_net_local_port(int sock);
/* net.accept(sock) — accepts one TCP connection, performs the CONNECT /
   CONNECT_OK handshake (negotiation or FORCE validation) and returns the
   connected handle in *out. */
int bx_net_accept(int sock, int *out, char *err, size_t err_cap);
/* net.connect(host, port [, force_size]) — TCP connect + sends CONNECT.
   force_size 0 = normal negotiation; otherwise FORCE flag with that size. */
int bx_net_connect(const char *host, int port, int force_size, int *out,
                   char *err, size_t err_cap);
/* net.send(sock, str) — queues the data as DATA chunks (chunk size negotiated
   or forced; <= BX_NET_MAX_PAYLOAD regardless).  Completion is ensured by
   net.flush() / net.close() / the next net.send() / net.recv(). */
int bx_net_send(int sock, const char *data, size_t len, size_t *queued,
                char *err, size_t err_cap);
/* net.flush(sock) — wait until every queued chunk is acknowledged (resending
   on timeout; raises TIMEOUT_FORCED_DISCONNECT after BX_NET_MAX_RETRIES). */
int bx_net_flush(int sock, char *err, size_t err_cap);
/* net.recv(sock, max_bytes) — receive up to max_bytes.  *eof=1 means clean end
   of stream; *timedout=1 means nothing arrived (out is empty).  *out is
   malloc'd on success with *outlen > 0. */
int bx_net_recv(int sock, size_t max_bytes, char **out, size_t *outlen,
                int *eof, int *timedout, char *err, size_t err_cap);
/* net.send_file(sock, path) — FILE_START + DATA loop + FILE_END, queued. */
int bx_net_send_file(int sock, const char *path, unsigned long long *bytes,
                     char *err, size_t err_cap);
/* net.recv_file(sock, path) — receive one file into path.  *name receives the
   announced file name (truncated to name_cap). */
int bx_net_recv_file(int sock, const char *path, char *name, size_t name_cap,
                     unsigned long long *bytes, char *err, size_t err_cap);
/* net.close(sock) — DISCONNECT handshake when connected (force-closed after
   timeout), always frees the handle. */
int bx_net_close(int sock, char *err, size_t err_cap);
/* net.settimeout(sock, seconds); 0 = non-blocking. */
int bx_net_settimeout(int sock, double seconds, char *err, size_t err_cap);
/* net.setheartbeat(sock, seconds); 0 = disabled. */
int bx_net_setheartbeat(int sock, double seconds, char *err, size_t err_cap);
/* Negotiated chunk size of a connected handle, or 0 if unavailable. */
uint32_t bx_net_chunk(int sock);
/* net.negotiate(a, b) — largest common chunk size, 0 if none. */
int bx_net_negotiate(const uint32_t *a, int na, const uint32_t *b, int nb,
                     uint32_t *out);

/* ── test hooks (examples / proto tests only) ───────────────────────────── */
void bx_net_test_drop(int sock, int count);  /* drop the next `count` writes */
void bx_net_test_dup(int sock, int count);   /* send the next `count` writes twice */
/* Switch a connected socket between the normal Package ACK path (0) and the
   legacy per-frame DATA/DATA_ACK path (1).  Must be set the same way on both
   ends; used by the raw-frame compatibility tests. */
void bx_net_test_legacy(int sock, int on);
int  bx_net_test_fd(int sock);               /* -1 for an invalid/closed handle */
/* Write a raw frame header with arbitrary (possibly lying) fields, followed by
   payload_len bytes from payload.  Used to exercise the receiver's rejection
   of malformed / oversized frames.  Returns 1 on success, 0 on error. */
int  bx_net_test_raw(int sock, unsigned type, uint32_t tag, uint32_t next_tag,
                     uint32_t length, const void *payload, size_t payload_len);

/* Packet type name for error messages ("DATA", "CONNECT", ...). */
const char *bx_net_type_name(unsigned type);

/* Close every live socket (used on forced reset paths). */
void bx_net_shutdown_all(void);
/* Close every live socket in an owned table (BxVmCtx.net_socks) and free it.
   Called by bx_vm_ctx_free when an instance is destroyed. */
void bx_net_table_free(void *table);

#endif /* BX_NET_H */
