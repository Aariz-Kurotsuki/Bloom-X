/* tools/netbench/bench_net.c — C driver for the cross-language TCP benchmark.
 *
 * Raw POSIX sockets, no framing: the baseline "as fast as a socket gets".
 * Usage:
 *   bench_net_c server <port>
 *   bench_net_c client <port> <bytes> <rounds>
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int write_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

static int read_exact(int fd, void *buf, size_t n) {
    char *p = (char *)buf;
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s server|client port [bytes] [rounds]\n", argv[0]); return 2; }
    int port = atoi(argv[2]);
    int one = 1;
    if (strcmp(argv[1], "server") == 0) {
        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        if (lfd < 0) return 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons((unsigned short)port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(lfd, 1) != 0) { perror("bind/listen"); return 1; }
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) return 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        close(lfd);

        /* Phase 1: drain until the 1-byte "K" end marker (it follows the payload) */
        char buf[65536];
        long long total = 0;
        for (;;) {
            ssize_t r = recv(fd, buf, sizeof(buf), 0);
            if (r <= 0) break;
            total += r;
            if (buf[r - 1] == 'K') break;
        }
        char ok = 'K';
        if (!write_all(fd, &ok, 1)) return 1;

        /* Phase 2: echo until "Q" */
        for (;;) {
            char m[4096];
            if (!read_exact(fd, m, 64)) break;
            if (!write_all(fd, m, 64)) break;
            if (memcmp(m, "Q", 1) == 0) break;
        }
        close(fd);
        printf("server done %lld\n", total);
        return 0;
    }

    if (strcmp(argv[1], "client") != 0) return 2;
    long long nbytes = argc > 3 ? atoll(argv[3]) : 33554432;
    int rounds = argc > 4 ? atoi(argv[4]) : 2000;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("connect"); return 1; }

    static char blk[65536];
    for (int i = 0; i < (int)sizeof(blk); i++) blk[i] = "0123456789abcdef"[i & 15];

    /* Phase 1: stream + end marker, wait for the ACK */
    double t0 = now_s();
    long long sent = 0;
    while (sent < nbytes) {
        if (!write_all(fd, blk, sizeof(blk))) return 1;
        sent += (long long)sizeof(blk);
    }
    if (!write_all(fd, "K", 1)) return 1;
    char ack;
    if (!read_exact(fd, &ack, 1)) return 1;
    double t1 = now_s();
    printf("THROUGHPUT %lld %.9f\n", nbytes, t1 - t0);

    /* Phase 2: 64-byte request, echo back */
    char msg[64], rb[64];
    memset(msg, 'p', sizeof(msg));
    memcpy(msg, "ping ", 5);
    double t2 = now_s();
    int done = 0;
    for (int i = 0; i < rounds; i++) {
        if (!write_all(fd, msg, 64)) break;
        if (!read_exact(fd, rb, 64)) break;
        done++;
    }
    double t3 = now_s();
    printf("LATENCY %d %.9f\n", done, t3 - t2);

    if (!write_all(fd, "Q", 1)) return 1;
    close(fd);
    printf("client done\n");
    return 0;
}
