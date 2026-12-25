#!/usr/bin/env bun
// bench_aurora.js — Bun (bun:ffi) driver for the AURORA sky+water benchmark.
//
// Ports the same build_rows / build_ridge / build_columns / draw_sky /
// draw_water functions as examples/06-ffi/gfx_aurora.bx and drives the same
// shim/libbxgfx.so through bun:ffi. `sin`/`cos` are the C libm functions too,
// so float results match the C / Python / BloomX drivers bit-for-bit.
//
// Usage: bun bench_aurora.js <path-to-libbxgfx.so> [label]
// Prints: "<label> aurora 20 <seconds> <checksum>"
import { dlopen, FFIType } from "bun:ffi";

const W = 640, H = 400, CELL = 4, GW = 160, GH = 100, HORIZON = 72;
const MOON_X = 134.0;

const libPath = process.argv[2];
const label = process.argv[3] || "bun";
const lib = dlopen(libPath, {
  create_window: { args: [FFIType.i32, FFIType.i32, FFIType.cstring], returns: FFIType.ptr },
  fill_rect: { args: [FFIType.ptr, FFIType.i32, FFIType.i32, FFIType.i32, FFIType.i32, FFIType.i32], returns: FFIType.void },
  clear: { args: [FFIType.ptr, FFIType.i32], returns: FFIType.void },
  present: { args: [FFIType.ptr], returns: FFIType.void },
  get_pixel: { args: [FFIType.ptr, FFIType.i32, FFIType.i32], returns: FFIType.i32 },
  destroy_window: { args: [FFIType.ptr], returns: FFIType.void },
});
const lm = dlopen("libm.so.6", {
  sin: { args: [FFIType.f64], returns: FFIType.f64 },
  cos: { args: [FFIType.f64], returns: FFIType.f64 },
});
const sin = lm.symbols.sin;
const cos = lm.symbols.cos;
const S = lib.symbols;

// C round(): halfway cases away from zero (BloomX num.round).
function cround(x) {
  return x >= 0.0 ? Math.floor(x + 0.5) : -Math.floor(-x + 0.5);
}

function pack_rgb(r, g, b) {
  if (r < 0.0) r = 0.0;
  if (g < 0.0) g = 0.0;
  if (b < 0.0) b = 0.0;
  if (r > 255.0) r = 255.0;
  if (g > 255.0) g = 255.0;
  if (b > 255.0) b = 255.0;
  return cround(r) * 65536 + cround(g) * 256 + cround(b);
}

const WT = [16.0, 195.0, 125.0, 110.0, 55.0, 80.0,
            140.0, 45.0, 195.0, 80.0, 60.0, 45.0];

const sr = [], sg = [], sb = [], wr = [], wg = [], wb = [];
for (let y = 0; y < HORIZON; y++) {
  const u = y * 1.0 / (HORIZON - 1);
  const glow = u * u * u;
  sr.push(4.0 + 8.0 * u + 4.0 * u * u + 10.0 * glow);
  sg.push(6.0 + 11.0 * u + 11.0 * u * u + 6.0 * glow);
  sb.push(22.0 + 28.0 * u + 22.0 * u * u + 16.0 * glow);
}
for (let y = 0; y < GH; y++) {
  const k = y - HORIZON;
  if (k < 0) {
    wr.push(0.0); wg.push(0.0); wb.push(0.0);
  } else {
    const depth = k * 1.0 / (GH - HORIZON - 1);
    let line = 1.0 - depth * 6.0;
    if (line < 0.0) line = 0.0;
    wr.push(3.0 + 2.0 * depth + 20.0 * line);
    wg.push(8.0 + 5.0 * depth + 34.0 * line);
    wb.push(22.0 + 8.0 * depth + 30.0 * line);
  }
}

const ridge = [];
for (let x = 0; x < GW; x++) {
  const fx = x * 1.0;
  const v = 65.5 + 2.4 * sin(fx * 0.075 + 0.4) + 1.4 * sin(fx * 0.17 + 2.1)
            + 0.7 * sin(fx * 0.39 + 0.9);
  let rv = cround(v);
  if (rv < 60) rv = 60;
  if (rv > 70) rv = 70;
  ridge.push(rv);
}

const ea = new Float64Array(GW), eb = new Float64Array(GW);
const ha = new Float64Array(GW), hb = new Float64Array(GW);
const ra = new Float64Array(GW), rb = new Float64Array(GW);
const blo = new Float64Array(GW), bhi = new Float64Array(GW);

function build_columns(t) {
  for (let x = 0; x < GW; x++) {
    const fx = x * 1.0;
    ea[x] = 38.0 + 8.5 * sin(fx * 0.045 + 0.8 * t)
            + 3.5 * sin(fx * 0.105 - 1.1 * t + 1.0)
            + 1.8 * sin(fx * 0.021 + 0.4 * t + 2.0);
    eb[x] = 49.0 + 6.5 * sin(fx * 0.058 - 0.6 * t + 2.2)
            + 2.8 * sin(fx * 0.13 + 0.95 * t + 0.3);
    ha[x] = 17.0 + 5.0 * sin(fx * 0.09 - 0.5 * t + 1.3);
    hb[x] = 11.0 + 3.0 * sin(fx * 0.11 + 0.7 * t + 2.0);
    ra[x] = 0.62 + 0.38 * Math.abs(sin(fx * 0.52 + 2.4 * t
                                       + 0.35 * cos(fx * 0.07 + 0.3 * t)));
    rb[x] = 0.55 + 0.45 * Math.abs(sin(fx * 0.37 - 1.8 * t + 0.7));
  }
  for (let i = 0; i < GW; i++) {
    const alo = ea[i] - ha[i];
    const blo_v = eb[i] - hb[i];
    let lo = alo;
    if (blo_v < lo) lo = blo_v;
    const ahi = ea[i] + 3.5;
    const bhi_v = eb[i] + 2.8;
    let hi = ahi;
    if (bhi_v > hi) hi = bhi_v;
    blo[i] = lo - 1.0;
    bhi[i] = hi + 1.0;
  }
}

const fill_rect = S.fill_rect;

function draw_sky(win, step) {
  const [ar, ag, ab, acr, acg, acb, br, bg, bb, bcr, bcg, bcb] = WT;
  const cell = CELL;
  for (let cy = 0; cy < HORIZON; cy += step) {
    const px_row = cy * cell;
    const tile = cell * step;
    const base_r = sr[cy], base_g = sg[cy], base_b = sb[cy];
    const yf = cy * 1.0;
    const base_col = pack_rgb(base_r, base_g, base_b);
    for (let cx = 0; cx < GW; cx += step) {
      let col = base_col;
      const rg = ridge[cx];
      if (cy >= rg) {
        const below = cy - rg;
        let rv, gv, bv;
        if (below === 0) {
          const rim = ra[cx], rim2 = rb[cx];
          rv = 18.0 + 22.0 * rim + 12.0 * rim2;
          gv = 30.0 + 54.0 * rim + 14.0 * rim2;
          bv = 58.0 + 38.0 * rim + 44.0 * rim2;
        } else {
          rv = 5.0 + 0.2 * below;
          gv = 8.0 + 0.5 * below;
          bv = 23.0 + 0.9 * below;
        }
        col = pack_rgb(rv, gv, bv);
      } else {
        let gA = 0.0, gB = 0.0;
        if (yf > blo[cx] && yf < bhi[cx]) {
          const eav = ea[cx], hav = ha[cx], rav = ra[cx];
          const ebv = eb[cx], hbv = hb[cx], rbv = rb[cx];
          if (yf <= eav) {
            const d = (eav - yf) / hav;
            if (d < 1.0) { const k = 1.0 - d; gA = k * k * rav; }
          } else {
            const d = (yf - eav) / 3.5;
            if (d < 1.0) { const k = 1.0 - d; gA = k * k * rav; }
          }
          if (yf <= ebv) {
            const d = (ebv - yf) / hbv;
            if (d < 1.0) { const k = 1.0 - d; gB = k * k * rbv; }
          } else {
            const d = (yf - ebv) / 2.8;
            if (d < 1.0) { const k = 1.0 - d; gB = k * k * rbv; }
          }
        }
        if (gA !== 0.0 || gB !== 0.0) {
          const gA2 = gA * gA;
          const gB2 = gB * gB;
          const rA3 = gA2 * gA;
          const rB3 = gB2 * gB;
          let rv = base_r + ar * gA + acr * rA3 + br * gB + bcr * rB3;
          let gv = base_g + ag * gA + acg * rA3 + bg * gB + bcg * rB3;
          let bv = base_b + ab * gA + acb * rA3 + bb * gB + bcb * rB3;
          if (gA > 0.72) {
            const hi = (gA - 0.72) * 3.2;
            rv = rv + 26.0 * hi;
            gv = gv + 20.0 * hi;
            bv = bv + 18.0 * hi;
          }
          col = pack_rgb(rv, gv, bv);
        }
      }
      fill_rect(win, cx * cell, px_row, tile, tile, col);
    }
  }
}

function draw_water(win, t, step) {
  const [ar, ag, ab, acr, acg, acb, br, bg, bb, bcr, bcg, bcb] = WT;
  const cell = CELL;
  const gw = GW, hor = HORIZON, gh = GH;
  const rows = gh - hor;
  const sh = [], wob = [];
  for (let k = 0; k < rows; k++) {
    const fk = k * 1.0;
    sh.push(0.74 + 0.20 * sin(fk * 0.85 + 2.1 * t)
            + 0.08 * cos(fk * 2.2 - 1.4 * t));
    wob.push(cround(2.1 * sin(fk * 0.72 + 1.9 * t)));
  }
  const moon_cx = cround(MOON_X);
  for (let cy = hor; cy < gh; cy += step) {
    const krow = cy - hor;
    const px_row = cy * cell;
    const tile = cell * step;
    const mir_y = hor - (krow + 1) * 1.45;
    const fade = 1.0 - 0.52 * krow / (rows - 1);
    const row_sh = sh[krow];
    const refl = 0.48 * row_sh * fade;
    const wobble = wob[krow];
    const base_r = wr[cy], base_g = wg[cy], base_b = wb[cy];
    const base_col = pack_rgb(base_r, base_g, base_b);
    for (let cx = 0; cx < gw; cx += step) {
      let sx = cx + wobble;
      if (sx < 0) sx = 0;
      if (sx >= gw) sx = gw - 1;
      let gA = 0.0, gB = 0.0;
      const dm = Math.abs(cx - moon_cx);
      const has_road = dm < 7.0;
      if (mir_y > blo[sx] && mir_y < bhi[sx]) {
        const eav = ea[sx], hav = ha[sx], rav = ra[sx];
        const ebv = eb[sx], hbv = hb[sx], rbv = rb[sx];
        if (mir_y <= eav) {
          const d = (eav - mir_y) / hav;
          if (d < 1.0) { const kk = 1.0 - d; gA = kk * kk * rav; }
        } else {
          const d = (mir_y - eav) / 3.5;
          if (d < 1.0) { const kk = 1.0 - d; gA = kk * kk * rav; }
        }
        if (mir_y <= ebv) {
          const d = (ebv - mir_y) / hbv;
          if (d < 1.0) { const kk = 1.0 - d; gB = kk * kk * rbv; }
        } else {
          const d = (mir_y - ebv) / 2.8;
          if (d < 1.0) { const kk = 1.0 - d; gB = kk * kk * rbv; }
        }
      }
      let col = base_col;
      if (gA !== 0.0 || gB !== 0.0 || has_road) {
        let rv = base_r, gv = base_g, bv = base_b;
        if (gA !== 0.0 || gB !== 0.0) {
          const gA2 = gA * gA;
          const gB2 = gB * gB;
          const rA3 = gA2 * gA;
          const rB3 = gB2 * gB;
          rv = base_r + (ar * gA + acr * rA3 + br * gB + bcr * rB3) * refl;
          gv = base_g + (ag * gA + acg * rA3 + bg * gB + bcg * rB3) * refl;
          bv = base_b + (ab * gA + acb * rA3 + bb * gB + bcb * rB3) * refl;
        }
        if (has_road) {
          const mw = (7.0 - dm) / 7.0;
          const path = mw * mw * row_sh * fade;
          rv = rv + 135.0 * path;
          gv = gv + 118.0 * path;
          bv = bv + 78.0 * path;
        }
        col = pack_rgb(rv, gv, bv);
      }
      fill_rect(win, cx * cell, px_row, tile, tile, col);
    }
  }
}

const win = S.create_window(W, H, Buffer.from("aurora_bench\0"));
if (win === null) {
  console.log("could not create window");
  process.exit(1);
}
const frames = 20;
const t0 = process.hrtime.bigint();
for (let f = 0; f < frames; f++) {
  const t = 2.4 + f * 0.016;
  build_columns(t);
  S.clear(win, 0);
  draw_sky(win, 1);
  draw_water(win, t, 1);
  S.present(win);
}
const dt = Number(process.hrtime.bigint() - t0) / 1e9;
let cs = 0;
for (let k = 0; k < 16; k++) {
  const px = 40 + (k % 4) * 120;
  const py = 60 + Math.floor(k / 4) * 88;
  cs += S.get_pixel(win, px, py);
}
// Full-framebuffer rolling hash (32-bit), bytes R, G, B.
let fh = 2166136261;
for (let y = 0; y < H; y++) {
  for (let x = 0; x < W; x++) {
    let c = S.get_pixel(win, x, y);
    if (c < 0) c = 0;
    fh = (Math.imul(fh, 16777619) + (c & 255)) >>> 0;
    fh = (Math.imul(fh, 16777619) + ((c >> 8) & 255)) >>> 0;
    fh = (Math.imul(fh, 16777619) + ((c >> 16) & 255)) >>> 0;
  }
}
console.log(`${label} aurora ${frames} ${dt} ${cs} ${fh}`);
S.destroy_window(win);
