#!/usr/bin/env python3
"""Gate 3a-2/3b/3c Python ctypes driver (same helper library)."""
import ctypes
import sys
import time

wl = sys.argv[1]
n = int(sys.argv[2])
lib = ctypes.CDLL("./g3benchlib.so")

class Point(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int32), ("y", ctypes.c_double)]

if wl == "in_list":
    lib.sum4_i32.argtypes = [ctypes.POINTER(ctypes.c_int32), ctypes.c_int32]
    lib.sum4_i32.restype = ctypes.c_int32
    xs = (ctypes.c_int32 * 4)(1, 2, 3, 4)
    acc = 0
    t0 = time.perf_counter()
    for i in range(n):
        acc = (acc + lib.sum4_i32(xs, 4)) % 1000000007
    dt = time.perf_counter() - t0
    print("python", wl, n, "%.9f" % dt, acc)
elif wl == "struct_in":
    lib.norm2_in.argtypes = [ctypes.POINTER(Point)]
    lib.norm2_in.restype = ctypes.c_double
    p = Point(3, 4.5)
    acc = 0.0
    t0 = time.perf_counter()
    for i in range(n):
        acc += lib.norm2_in(ctypes.byref(p))
    dt = time.perf_counter() - t0
    print("python", wl, n, "%.9f" % dt, "%.6f" % acc)
elif wl == "struct_value":
    lib.add_point.argtypes = [Point, Point]
    lib.add_point.restype = Point
    a = Point(3, 4.5)
    b = Point(1, 0.5)
    acc = 0.0
    t0 = time.perf_counter()
    for i in range(n):
        r = lib.add_point(a, b)
        acc += r.y
    dt = time.perf_counter() - t0
    print("python", wl, n, "%.9f" % dt, "%.6f" % acc)
elif wl == "struct_out":
    lib.fill_point.argtypes = [ctypes.POINTER(Point)]
    lib.fill_point.restype = ctypes.c_int32
    o = Point(0, 0.0)
    acc = 0
    t0 = time.perf_counter()
    for i in range(n):
        acc = (acc + lib.fill_point(ctypes.byref(o))) % 1000000007
    dt = time.perf_counter() - t0
    print("python", wl, n, "%.9f" % dt, acc)
elif wl == "callback":
    CB = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_int32, ctypes.c_int32)
    lib.apply_bin.argtypes = [ctypes.c_int32, ctypes.c_int32, CB]
    lib.apply_bin.restype = ctypes.c_int32
    cb = CB(lambda a, b: a + b)
    acc = 0
    t0 = time.perf_counter()
    for i in range(n):
        acc = (acc + lib.apply_bin(10, 20, cb)) % 1000000007
    dt = time.perf_counter() - t0
    print("python", wl, n, "%.9f" % dt, acc)
else:
    sys.exit(2)
