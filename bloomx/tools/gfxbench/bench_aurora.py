#!/usr/bin/env python3
"""bench_aurora.py — Python ctypes driver for the AURORA sky+water benchmark.

Ports the same build_rows / build_ridge / build_columns / draw_sky / draw_water
functions as examples/06-ffi/gfx_aurora.bx and tools/gfxbench/bench_aurora.bx
and drives the same shim/libbxgfx.so under SDL_VIDEODRIVER=dummy.

Usage: bench_aurora.py <path-to-libbxgfx.so> [label]
Prints: "<label> aurora 20 <seconds> <checksum>"
"""
import ctypes
import math
import sys
import time

W, H, CELL, GW, GH, HORIZON = 640, 400, 4, 160, 100, 72
MOON_X = 134.0
sin = math.sin
cos = math.cos


def c_round(x):
    """C round(): halfway cases away from zero (BloomX num.round)."""
    if x >= 0.0:
        return int(math.floor(x + 0.5))
    return -int(math.floor(-x + 0.5))


def pack_rgb(r, g, b):
    if r < 0.0:
        r = 0.0
    if g < 0.0:
        g = 0.0
    if b < 0.0:
        b = 0.0
    if r > 255.0:
        r = 255.0
    if g > 255.0:
        g = 255.0
    if b > 255.0:
        b = 255.0
    return c_round(r) * 65536 + c_round(g) * 256 + c_round(b)


def palette_weights(p):
    if p == 1:
        return [200.0, 120.0, 18.0, 55.0, 90.0, 110.0,
                190.0, 35.0, 105.0, 50.0, 70.0, 75.0]
    if p == 2:
        return [18.0, 150.0, 220.0, 110.0, 75.0, 35.0,
                135.0, 55.0, 225.0, 65.0, 60.0, 30.0]
    return [16.0, 195.0, 125.0, 110.0, 55.0, 80.0,
            140.0, 45.0, 195.0, 80.0, 60.0, 45.0]


def build_rows():
    sr, sg, sb, wr, wg, wb = [], [], [], [], [], []
    for y in range(HORIZON):
        u = y * 1.0 / (HORIZON - 1)
        glow = u * u * u
        sr.append(4.0 + 8.0 * u + 4.0 * u * u + 10.0 * glow)
        sg.append(6.0 + 11.0 * u + 11.0 * u * u + 6.0 * glow)
        sb.append(22.0 + 28.0 * u + 22.0 * u * u + 16.0 * glow)
    for y in range(GH):
        k = y - HORIZON
        if k < 0:
            wr.append(0.0)
            wg.append(0.0)
            wb.append(0.0)
        else:
            depth = k * 1.0 / (GH - HORIZON - 1)
            line = 1.0 - depth * 6.0
            if line < 0.0:
                line = 0.0
            wr.append(3.0 + 2.0 * depth + 20.0 * line)
            wg.append(8.0 + 5.0 * depth + 34.0 * line)
            wb.append(22.0 + 8.0 * depth + 30.0 * line)
    return sr, sg, sb, wr, wg, wb


def build_ridge():
    ridge = []
    for x in range(GW):
        fx = x * 1.0
        v = (65.5 + 2.4 * sin(fx * 0.075 + 0.4) + 1.4 * sin(fx * 0.17 + 2.1)
             + 0.7 * sin(fx * 0.39 + 0.9))
        rv = c_round(v)
        if rv < 60:
            rv = 60
        if rv > 70:
            rv = 70
        ridge.append(rv)
    return ridge


def build_columns(t):
    ea, eb, ha, hb, ra, rb = [], [], [], [], [], []
    for x in range(GW):
        fx = x * 1.0
        a = (38.0 + 8.5 * sin(fx * 0.045 + 0.8 * t)
             + 3.5 * sin(fx * 0.105 - 1.1 * t + 1.0)
             + 1.8 * sin(fx * 0.021 + 0.4 * t + 2.0))
        b = (49.0 + 6.5 * sin(fx * 0.058 - 0.6 * t + 2.2)
             + 2.8 * sin(fx * 0.13 + 0.95 * t + 0.3))
        ah = 17.0 + 5.0 * sin(fx * 0.09 - 0.5 * t + 1.3)
        bh = 11.0 + 3.0 * sin(fx * 0.11 + 0.7 * t + 2.0)
        ar = 0.62 + 0.38 * abs(sin(fx * 0.52 + 2.4 * t
                                   + 0.35 * cos(fx * 0.07 + 0.3 * t)))
        br = 0.55 + 0.45 * abs(sin(fx * 0.37 - 1.8 * t + 0.7))
        ea.append(a)
        eb.append(b)
        ha.append(ah)
        hb.append(bh)
        ra.append(ar)
        rb.append(br)
    return ea, eb, ha, hb, ra, rb


def band(ea, eb, ha, hb):
    lo_arr, hi_arr = [], []
    for i in range(GW):
        alo = ea[i] - ha[i]
        blo = eb[i] - hb[i]
        lo = alo
        if blo < lo:
            lo = blo
        ahi = ea[i] + 3.5
        bhi = eb[i] + 2.8
        hi = ahi
        if bhi > hi:
            hi = bhi
        lo_arr.append(lo - 1.0)
        hi_arr.append(hi + 1.0)
    return lo_arr, hi_arr


def draw_sky(fill_rect, win, wt, ea, eb, ha, hb, ra, rb, sr, sg, sb,
             ridge, step):
    (ar, ag, ab, acr, acg, acb, br, bg, bb, bcr, bcg, bcb) = wt
    cell = CELL
    drawn = 0
    blo, bhi = band(ea, eb, ha, hb)
    cy = 0
    while cy < HORIZON:
        px_row = cy * cell
        tile = cell * step
        base_r = sr[cy]
        base_g = sg[cy]
        base_b = sb[cy]
        yf = cy * 1.0
        base_col = pack_rgb(base_r, base_g, base_b)
        cx = 0
        while cx < GW:
            col = base_col
            rg = ridge[cx]
            if cy >= rg:
                below = cy - rg
                if below == 0:
                    rim = ra[cx]
                    rim2 = rb[cx]
                    rv = 18.0 + 22.0 * rim + 12.0 * rim2
                    gv = 30.0 + 54.0 * rim + 14.0 * rim2
                    bv = 58.0 + 38.0 * rim + 44.0 * rim2
                else:
                    rv = 5.0 + 0.2 * below
                    gv = 8.0 + 0.5 * below
                    bv = 23.0 + 0.9 * below
                col = pack_rgb(rv, gv, bv)
            else:
                gA = 0.0
                gB = 0.0
                if yf > blo[cx] and yf < bhi[cx]:
                    eav = ea[cx]
                    hav = ha[cx]
                    rav = ra[cx]
                    ebv = eb[cx]
                    hbv = hb[cx]
                    rbv = rb[cx]
                    if yf <= eav:
                        d = (eav - yf) / hav
                        if d < 1.0:
                            k = 1.0 - d
                            gA = k * k * rav
                    else:
                        d = (yf - eav) / 3.5
                        if d < 1.0:
                            k = 1.0 - d
                            gA = k * k * rav
                    if yf <= ebv:
                        d = (ebv - yf) / hbv
                        if d < 1.0:
                            k = 1.0 - d
                            gB = k * k * rbv
                    else:
                        d = (yf - ebv) / 2.8
                        if d < 1.0:
                            k = 1.0 - d
                            gB = k * k * rbv
                if gA != 0.0 or gB != 0.0:
                    gA2 = gA * gA
                    gB2 = gB * gB
                    rA3 = gA2 * gA
                    rB3 = gB2 * gB
                    rv = base_r + ar * gA + acr * rA3 + br * gB + bcr * rB3
                    gv = base_g + ag * gA + acg * rA3 + bg * gB + bcg * rB3
                    bv = base_b + ab * gA + acb * rA3 + bb * gB + bcb * rB3
                    if gA > 0.72:
                        hi = (gA - 0.72) * 3.2
                        rv = rv + 26.0 * hi
                        gv = gv + 20.0 * hi
                        bv = bv + 18.0 * hi
                    col = pack_rgb(rv, gv, bv)
            fill_rect(win, cx * cell, px_row, tile, tile, col)
            drawn += 1
            cx += step
        cy += step
    return drawn


def draw_water(fill_rect, win, wt, ea, eb, ha, hb, ra, rb, wr, wg, wb,
               t, step):
    (ar, ag, ab, acr, acg, acb, br, bg, bb, bcr, bcg, bcb) = wt
    cell = CELL
    gw = GW
    hor = HORIZON
    gh = GH
    rows = gh - hor
    sh, wob = [], []
    for k in range(rows):
        fk = k * 1.0
        sh.append(0.74 + 0.20 * sin(fk * 0.85 + 2.1 * t)
                  + 0.08 * cos(fk * 2.2 - 1.4 * t))
        wob.append(c_round(2.1 * sin(fk * 0.72 + 1.9 * t)))
    wlo, whi = band(ea, eb, ha, hb)
    drawn = 0
    cy = hor
    moon_cx = c_round(MOON_X)
    while cy < gh:
        krow = cy - hor
        px_row = cy * cell
        tile = cell * step
        mir_y = hor - (krow + 1) * 1.45
        fade = 1.0 - 0.52 * krow / (rows - 1)
        row_sh = sh[krow]
        refl = 0.48 * row_sh * fade
        wobble = wob[krow]
        base_r = wr[cy]
        base_g = wg[cy]
        base_b = wb[cy]
        base_col = pack_rgb(base_r, base_g, base_b)
        cx = 0
        while cx < gw:
            sx = cx + wobble
            if sx < 0:
                sx = 0
            if sx >= gw:
                sx = gw - 1
            gA = 0.0
            gB = 0.0
            dm = abs(cx - moon_cx)
            has_road = dm < 7.0
            if mir_y > wlo[sx] and mir_y < whi[sx]:
                eav = ea[sx]
                hav = ha[sx]
                rav = ra[sx]
                ebv = eb[sx]
                hbv = hb[sx]
                rbv = rb[sx]
                if mir_y <= eav:
                    d = (eav - mir_y) / hav
                    if d < 1.0:
                        kk = 1.0 - d
                        gA = kk * kk * rav
                else:
                    d = (mir_y - eav) / 3.5
                    if d < 1.0:
                        kk = 1.0 - d
                        gA = kk * kk * rav
                if mir_y <= ebv:
                    d = (ebv - mir_y) / hbv
                    if d < 1.0:
                        kk = 1.0 - d
                        gB = kk * kk * rbv
                else:
                    d = (mir_y - ebv) / 2.8
                    if d < 1.0:
                        kk = 1.0 - d
                        gB = kk * kk * rbv
            col = base_col
            if gA != 0.0 or gB != 0.0 or has_road:
                rv = base_r
                gv = base_g
                bv = base_b
                if gA != 0.0 or gB != 0.0:
                    gA2 = gA * gA
                    gB2 = gB * gB
                    rA3 = gA2 * gA
                    rB3 = gB2 * gB
                    rv = base_r + (ar * gA + acr * rA3 + br * gB + bcr * rB3) * refl
                    gv = base_g + (ag * gA + acg * rA3 + bg * gB + bcg * rB3) * refl
                    bv = base_b + (ab * gA + acb * rA3 + bb * gB + bcb * rB3) * refl
                if has_road:
                    mw = (7.0 - dm) / 7.0
                    path = mw * mw * row_sh * fade
                    rv = rv + 135.0 * path
                    gv = gv + 118.0 * path
                    bv = bv + 78.0 * path
                col = pack_rgb(rv, gv, bv)
            fill_rect(win, cx * cell, px_row, tile, tile, col)
            drawn += 1
            cx += step
        cy += step
    return drawn


def main():
    lib_path = sys.argv[1]
    label = sys.argv[2] if len(sys.argv) > 2 else "python"
    lib = ctypes.CDLL(lib_path)
    lib.create_window.argtypes = [ctypes.c_int32, ctypes.c_int32, ctypes.c_char_p]
    lib.create_window.restype = ctypes.c_void_p
    lib.fill_rect.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32,
                              ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
    lib.clear.argtypes = [ctypes.c_void_p, ctypes.c_int32]
    lib.present.argtypes = [ctypes.c_void_p]
    lib.get_pixel.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32]
    lib.get_pixel.restype = ctypes.c_int32
    lib.destroy_window.argtypes = [ctypes.c_void_p]
    fill_rect = lib.fill_rect

    win = lib.create_window(W, H, b"aurora_bench")
    if not win:
        print("could not create window")
        return 1
    rows = build_rows()
    sr, sg, sb, wr, wg, wb = rows
    wt = palette_weights(0)
    ridge = build_ridge()
    frames = 20
    t0 = time.perf_counter()
    for f in range(frames):
        t = 2.4 + f * 0.016
        ea, eb, ha, hb, ra, rb = build_columns(t)
        lib.clear(win, 0)
        draw_sky(fill_rect, win, wt, ea, eb, ha, hb, ra, rb,
                 sr, sg, sb, ridge, 1)
        draw_water(fill_rect, win, wt, ea, eb, ha, hb, ra, rb,
                   wr, wg, wb, t, 1)
        lib.present(win)
    dt = time.perf_counter() - t0
    cs = 0
    for k in range(16):
        px = 40 + (k % 4) * 120
        py = 60 + (k // 4) * 88
        cs += lib.get_pixel(win, px, py)
    # Full-framebuffer rolling hash (32-bit), bytes R, G, B.
    fh = 2166136261
    get_pixel = lib.get_pixel
    for y in range(H):
        for x in range(W):
            c = get_pixel(win, x, y)
            if c < 0:
                c = 0
            fh = (fh * 16777619 + (c & 255)) & 0xFFFFFFFF
            fh = (fh * 16777619 + ((c >> 8) & 255)) & 0xFFFFFFFF
            fh = (fh * 16777619 + ((c >> 16) & 255)) & 0xFFFFFFFF
    print("%s aurora %d %r %d %d" % (label, frames, dt, cs, fh))
    lib.destroy_window(win)
    return 0


if __name__ == "__main__":
    sys.exit(main())
