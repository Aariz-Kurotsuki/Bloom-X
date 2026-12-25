#!/usr/bin/env python3
"""bench_gfx.py — Python ctypes driver for the SDL2 shim benchmark.

Usage: bench_gfx.py <path-to-libbxgfx.so> <workload> [n]
Prints one line: "python <workload> <n> <seconds> <checksum>"
"""
import ctypes
import sys
import time


def main():
    lib_path = sys.argv[1]
    wl = sys.argv[2] if len(sys.argv) > 2 else "fill_rect"
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 200000
    lib = ctypes.CDLL(lib_path)
    lib.create_window.argtypes = [ctypes.c_int32, ctypes.c_int32, ctypes.c_char_p]
    lib.create_window.restype = ctypes.c_void_p
    lib.draw_pixel.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
    lib.fill_rect.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32,
                              ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
    lib.clear.argtypes = [ctypes.c_void_p, ctypes.c_int32]
    lib.present.argtypes = [ctypes.c_void_p]
    lib.get_pixel.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32]
    lib.get_pixel.restype = ctypes.c_int32
    lib.destroy_window.argtypes = [ctypes.c_void_p]

    win = lib.create_window(640, 480, b"gfxbench")
    if not win:
        print("could not create window")
        return 1
    lib.clear(win, 1054752)
    i = 0
    acc = 0
    t0 = time.perf_counter()
    if wl == "fill_rect":
        while i < n:
            c = 43605 + (i % 256) * 65536
            lib.fill_rect(win, (i * 17) % 600, (i * 29) % 440, 8, 8, c)
            i += 1
    elif wl == "pixel":
        while i < n:
            c = 43605 + (i % 256) * 65536
            lib.draw_pixel(win, (i * 17) % 640, (i * 29) % 480, c)
            i += 1
    elif wl == "present":
        while i < n:
            lib.clear(win, 1054752)
            lib.present(win)
            i += 1
    elif wl == "get_pixel":
        while i < n:
            acc += lib.get_pixel(win, (i * 17) % 640, (i * 29) % 480)
            i += 1
    else:
        print("unknown workload: " + wl)
        lib.destroy_window(win)
        return 1
    dt = time.perf_counter() - t0
    cs = 0
    for k in range(16):
        px = 40 + (k % 4) * 160
        py = 30 + (k // 4) * 140
        cs += lib.get_pixel(win, px, py)
    if wl == "get_pixel":
        cs += acc
    print("python %s %d %.9f %d" % (wl, n, dt, cs))
    lib.destroy_window(win)
    return 0


if __name__ == "__main__":
    sys.exit(main())
