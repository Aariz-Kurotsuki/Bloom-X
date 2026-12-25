#!/usr/bin/env bun
// bench_gfx.js — Bun (bun:ffi) driver for the SDL2 shim micro benchmark.
//
// Usage: bun bench_gfx.js <path-to-libbxgfx.so> <workload> [n]
// Prints one line: "bun <workload> <n> <seconds> <checksum>"
import { dlopen, FFIType } from "bun:ffi";

const libPath = process.argv[2];
const wl = process.argv[3] || "fill_rect";
const n = process.argv.length > 4 ? parseInt(process.argv[4], 10) : 200000;

const lib = dlopen(libPath, {
  create_window: { args: [FFIType.i32, FFIType.i32, FFIType.cstring], returns: FFIType.ptr },
  draw_pixel: { args: [FFIType.ptr, FFIType.i32, FFIType.i32, FFIType.i32], returns: FFIType.void },
  fill_rect: { args: [FFIType.ptr, FFIType.i32, FFIType.i32, FFIType.i32, FFIType.i32, FFIType.i32], returns: FFIType.void },
  clear: { args: [FFIType.ptr, FFIType.i32], returns: FFIType.void },
  present: { args: [FFIType.ptr], returns: FFIType.void },
  get_pixel: { args: [FFIType.ptr, FFIType.i32, FFIType.i32], returns: FFIType.i32 },
  destroy_window: { args: [FFIType.ptr], returns: FFIType.void },
});
const S = lib.symbols;

const win = S.create_window(640, 480, Buffer.from("gfxbench\0"));
if (win === null) {
  console.log("could not create window");
  process.exit(1);
}
S.clear(win, 1054752);
const t0 = process.hrtime.bigint();
let i = 0;
let acc = 0;
if (wl === "fill_rect") {
  while (i < n) {
    const c = 43605 + (i % 256) * 65536;
    S.fill_rect(win, (i * 17) % 600, (i * 29) % 440, 8, 8, c);
    i++;
  }
} else if (wl === "pixel") {
  while (i < n) {
    const c = 43605 + (i % 256) * 65536;
    S.draw_pixel(win, (i * 17) % 640, (i * 29) % 480, c);
    i++;
  }
} else if (wl === "present") {
  while (i < n) {
    S.clear(win, 1054752);
    S.present(win);
    i++;
  }
} else if (wl === "get_pixel") {
  while (i < n) {
    acc += S.get_pixel(win, (i * 17) % 640, (i * 29) % 480);
    i++;
  }
} else {
  console.log("unknown workload: " + wl);
  S.destroy_window(win);
  process.exit(1);
}
const dt = Number(process.hrtime.bigint() - t0) / 1e9;
let cs = 0;
for (let k = 0; k < 16; k++) {
  const px = 40 + (k % 4) * 160;
  const py = 30 + Math.floor(k / 4) * 140;
  cs += S.get_pixel(win, px, py);
}
if (wl === "get_pixel") cs += acc;
console.log(`bun ${wl} ${n} ${dt} ${cs}`);
S.destroy_window(win);
