#!/usr/bin/env python3
"""tools/netbench/bench_net.py — Python driver for the cross-language TCP benchmark.

Usage:
  bench_net.py server <port>
  bench_net.py client <port> <bytes> <rounds>
"""
import socket
import sys
import time


def recv_exact(conn, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def server(port):
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", port))
    ls.listen(1)
    conn, _ = ls.accept()
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    ls.close()

    # Phase 1: count bytes until the "K" end marker (last byte of the stream)
    total = 0
    last = b""
    while True:
        chunk = conn.recv(65536)
        if not chunk:
            break
        total += len(chunk)
        last = chunk[-1:]
        if chunk.endswith(b"K"):
            break
    conn.sendall(b"K")

    # Phase 2: echo 64-byte messages until "Q"
    while True:
        m = recv_exact(conn, 64)
        if m is None:
            break
        conn.sendall(m)
        if m[:1] == b"Q":
            break
    conn.close()
    print("server done", total)


def client(port, nbytes, rounds):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    s.connect(("127.0.0.1", port))

    blk = (b"0123456789abcdef" * 4096)
    t0 = time.perf_counter()
    sent = 0
    while sent < nbytes:
        s.sendall(blk)
        sent += len(blk)
    s.sendall(b"K")
    recv_exact(s, 1)
    t1 = time.perf_counter()
    print("THROUGHPUT %d %.9f" % (nbytes, t1 - t0))

    msg = b"ping " + b"x" * 59
    t2 = time.perf_counter()
    done = 0
    for _ in range(rounds):
        s.sendall(msg)
        r = recv_exact(s, 64)
        if r is None:
            break
        done += 1
    t3 = time.perf_counter()
    print("LATENCY %d %.9f" % (done, t3 - t2))

    s.sendall(b"Q")
    s.close()
    print("client done")


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "server":
        server(int(sys.argv[2]))
    elif len(sys.argv) >= 5 and sys.argv[1] == "client":
        client(int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]))
    else:
        sys.exit("usage: bench_net.py server <port> | client <port> <bytes> <rounds>")
