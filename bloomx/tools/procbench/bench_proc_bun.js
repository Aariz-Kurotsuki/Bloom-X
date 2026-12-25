#!/usr/bin/env bun
// tools/procbench/bench_proc_bun.js — Bun driver for the subprocess benchmark.
//
// Usage: bun bench_proc_bun.js <iters> <cat_iters> <bigfile> <bigfile_bytes>
// Prints: SPAWN <n> <seconds> / ECHO <n> <seconds> / CAT <n> <bytes> <seconds>
"use strict";

const [, , itersArg, citersArg, big, wantArg] = process.argv;
if (!wantArg) {
    console.error("usage: bench_proc_bun.js <iters> <cat_iters> <bigfile> <bigfile_bytes>");
    process.exit(2);
}
const iters = Number(itersArg), citers = Number(citersArg), want = Number(wantArg);

// stdin from /dev/null, stdout and stderr piped (captured into Buffers).
const run = (cmd) =>
    Bun.spawnSync({ cmd, stdin: "ignore", stdout: "pipe", stderr: "pipe" });
const now = () => Number(process.hrtime.bigint()) / 1e9;

// Warm-up (not timed).
let r = run(["/bin/true"]);
if (r.exitCode !== 0) process.exit(5);
r = run(["/bin/echo", "hello"]);
if (r.exitCode !== 0 || r.stdout.toString() !== "hello\n") process.exit(5);
r = run(["/bin/cat", big]);
if (r.exitCode !== 0 || r.stdout.length !== want) process.exit(5);

let t0 = now();
for (let i = 0; i < iters; i++) {
    r = run(["/bin/true"]);
    if (r.exitCode !== 0 || r.stdout.length !== 0 || r.stderr.length !== 0) process.exit(2);
}
console.log(`SPAWN ${iters} ${(now() - t0).toFixed(6)}`);

t0 = now();
for (let i = 0; i < iters; i++) {
    r = run(["/bin/echo", "hello"]);
    if (r.exitCode !== 0 || r.stdout.toString() !== "hello\n" || r.stderr.length !== 0) process.exit(3);
}
console.log(`ECHO ${iters} ${(now() - t0).toFixed(6)}`);

t0 = now();
for (let i = 0; i < citers; i++) {
    r = run(["/bin/cat", big]);
    if (r.exitCode !== 0 || r.stdout.length !== want || r.stderr.length !== 0) process.exit(4);
}
console.log(`CAT ${citers} ${want} ${(now() - t0).toFixed(6)}`);
