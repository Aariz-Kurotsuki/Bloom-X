#!/usr/bin/env python3
"""tools/ffibench/bench_cos.py — Python ctypes binding to C libm cos()."""
import ctypes
import sys
import time

n = int(sys.argv[1]) if len(sys.argv) > 1 else 2000000
libm = ctypes.CDLL("libm.so.6")
cos = libm.cos
cos.argtypes = [ctypes.c_double]
cos.restype = ctypes.c_double

x = 0.5
acc = 0.0
t0 = time.perf_counter()
for _ in range(n):
    acc += cos(x)
    x += 1e-6
dt = time.perf_counter() - t0
print("python_ctypes %d %.9f %.17g" % (n, dt, acc))

x = 0.5
acc = 0.0
t0 = time.perf_counter()
for _ in range(n):
    acc += x
    x += 1e-6
dt = time.perf_counter() - t0
print("python_plain %d %.9f %.17g" % (n, dt, acc))
