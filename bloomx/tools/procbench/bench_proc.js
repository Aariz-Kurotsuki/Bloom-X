#!/usr/bin/env node
// tools/procbench/bench_proc.js — Node driver for the subprocess benchmark.
//
// Usage: node bench_proc.js <iters> <cat_iters> <bigfile> <bigfile_bytes>
// Prints: SPAWN <n> <seconds> / ECHO <n> <seconds> / CAT <n> <bytes> <seconds>
"use strict";
const { spawnSync } = require("child_process");

const [, , itersArg, citersArg, big, wantArg] = process.argv;
if (!wantArg) {
    console.error("usage: bench_proc.js <iters> <cat_iters> <bigfile> <bigfile_bytes>");
    process.exit(2);
}
const iters = Number(itersArg), citers = Number(citersArg), want = Number(wantArg);

// stdin from /dev/null, stdout and stderr piped (captured into Buffer results).
const run = (cmd, args) =>
    spawnSync(cmd, args, { stdio: ["ignore", "pipe", "pipe"], maxBuffer: 1 << 30 });
const now = () => Number(process.hrtime.bigint()) / 1e9;

// Warm-up (not timed).
let r = run("/bin/true", []);
if (r.status !== 0) process.exit(5);
r = run("/bin/echo", ["hello"]);
if (r.status !== 0 || r.stdout.toString() !== "hello\n") process.exit(5);
r = run("/bin/cat", [big]);
if (r.status !== 0 || r.stdout.length !== want) process.exit(5);

let t0 = now();
for (let i = 0; i < iters; i++) {
    r = run("/bin/true", []);
    if (r.status !== 0 || r.stdout.length !== 0 || r.stderr.length !== 0) process.exit(2);
}
console.log(`SPAWN ${iters} ${(now() - t0).toFixed(6)}`);

t0 = now();
for (let i = 0; i < iters; i++) {
    r = run("/bin/echo", ["hello"]);
    if (r.status !== 0 || r.stdout.toString() !== "hello\n" || r.stderr.length !== 0) process.exit(3);
}
console.log(`ECHO ${iters} ${(now() - t0).toFixed(6)}`);

t0 = now();
for (let i = 0; i < citers; i++) {
    r = run("/bin/cat", [big]);
    if (r.status !== 0 || r.stdout.length !== want || r.stderr.length !== 0) process.exit(4);
}
console.log(`CAT ${citers} ${want} ${(now() - t0).toFixed(6)}`);
