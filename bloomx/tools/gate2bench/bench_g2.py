#!/usr/bin/env python3
"""bench_g2.py — Python ctypes bridge baseline for the Gate 2 FFI benchmark.

Usage: python3 bench_g2.py <workload> [n]
Prints one line: "python <workload> <n> <seconds> <checksums...>"
Runs the same loop as bench_g2.bx / bench_g2_c against ./g2lib.so.
"""
import ctypes
import sys
import time

wl = sys.argv[1] if len(sys.argv) > 1 else "str_arg"
n = int(sys.argv[2]) if len(sys.argv) > 2 else 500000

lib = ctypes.CDLL("./g2lib.so", use_errno=True)
S = lib

S.g2_greet.restype = ctypes.c_char_p
S.g2_offset.argtypes = [ctypes.c_char_p, ctypes.c_int64]
S.g2_offset.restype = ctypes.c_char_p
S.g2_maybe.argtypes = [ctypes.c_int64]
S.g2_maybe.restype = ctypes.c_char_p
S.g2_strlen.argtypes = [ctypes.c_char_p]
S.g2_strlen.restype = ctypes.c_int64
S.g2_bump.argtypes = [ctypes.c_int64]
S.g2_bump.restype = None
S.g2_counter_get.restype = ctypes.c_int64
S.g2_set_errno.argtypes = [ctypes.c_int64]
S.g2_set_errno.restype = ctypes.c_int64
S.g2_ok.restype = ctypes.c_int64
S.g2_imix3.argtypes = [ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
S.g2_imix3.restype = ctypes.c_int32
S.g2_echo_i64.argtypes = [ctypes.c_int64]
S.g2_echo_i64.restype = ctypes.c_int64
S.g2_echo_f64.argtypes = [ctypes.c_double]
S.g2_echo_f64.restype = ctypes.c_double
S.g2_is_nan.argtypes = [ctypes.c_double]
S.g2_is_nan.restype = ctypes.c_int64
S.g2_from_bits64.argtypes = [ctypes.c_int64]
S.g2_from_bits64.restype = ctypes.c_double

S_BYTES = b"abcdefghijklmnopqrstuvwxyz0123456789"
MOD = 1000000007


def out(*ck):
    print("python", wl, n, "%.9f" % dt, *ck, flush=True)


if wl == "str_arg":
    acc = 0
    t0 = time.perf_counter()
    for _ in range(n):
        acc = (acc + S.g2_strlen(S_BYTES)) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "str_return_static":
    acc = 0
    t0 = time.perf_counter()
    for _ in range(n):
        acc = (acc + len(S.g2_greet())) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "str_return_offset":
    acc = 0
    t0 = time.perf_counter()
    for _ in range(n):
        acc = (acc + len(S.g2_offset(S_BYTES, 5))) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "str_return_null":
    hits = nones = 0
    t0 = time.perf_counter()
    for i in range(n):
        r = S.g2_maybe(i % 2)
        if r is None:
            nones += 1
        else:
            hits += 1
    dt = time.perf_counter() - t0
    out(hits, nones)
elif wl == "none_return":
    nones = 0
    t0 = time.perf_counter()
    for _ in range(n):
        if S.g2_bump(1) is None:
            nones += 1
    dt = time.perf_counter() - t0
    out(nones, S.g2_counter_get() % MOD)
elif wl == "errno_set":
    acc = 0
    t0 = time.perf_counter()
    for _ in range(n):
        r = S.g2_set_errno(22)
        acc = (acc + r + ctypes.get_errno()) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "errno_clean":
    acc = 0
    t0 = time.perf_counter()
    for _ in range(n):
        ctypes.set_errno(0)
        r = S.g2_ok()
        acc = (acc + r + ctypes.get_errno()) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "native_int3":
    acc = 0
    t0 = time.perf_counter()
    for i in range(n):
        acc = (acc + S.g2_imix3(i % 1000000, (i + 1) % 1000000,
                                (i + 2) % 1000000)) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "native_float":
    x = 0.5
    acc = 0.0
    t0 = time.perf_counter()
    for _ in range(n):
        acc += S.g2_echo_f64(x)
        x += 0.5
    dt = time.perf_counter() - t0
    out(int(acc))
elif wl == "edge_i64":
    base = 9007199254740993
    acc = 0
    t0 = time.perf_counter()
    for i in range(n):
        v = S.g2_echo_i64(base + i % 7)
        acc = (acc + v % 1000003) % MOD
    dt = time.perf_counter() - t0
    out(acc)
elif wl == "edge_f64":
    nanv = S.g2_from_bits64(9221120237041090560)
    infv = S.g2_from_bits64(9218868437227405312)
    nacc = iacc = 0
    facc = 0.0
    t0 = time.perf_counter()
    for _ in range(n):
        nacc += S.g2_is_nan(nanv)
        iacc += S.g2_is_nan(infv)
        facc += S.g2_echo_f64(1.5)
    dt = time.perf_counter() - t0
    out(nacc, iacc, int(facc))
else:
    sys.stderr.write("unknown workload: %s\n" % wl)
    sys.exit(2)
