#!/usr/bin/env python3
"""sjit_harness.py — shared helpers for the SJIT differential test tools.

Run a BloomX program under a chosen build and environment, returning
(rc, stdout, stderr) as bytes.  The `sjit: ...` stats line printed by
BLOOMX_SJIT_STATS=1 goes to stderr; helpers strip it before byte-comparing
stderr so error output can be compared independently.
"""
import os
import re
import subprocess
import tempfile

STATS_RE = re.compile(
    rb"^sjit: entries=(\d+) native=(\d+) deopt=(\d+) errors=(\d+) "
    rb"declined=(\d+) compiled=(\d+)\n?$", re.M)


def run_bin(binary, path, env_extra=None, timeout=20):
    env = dict(os.environ)
    for k in ("BLOOMX_SJIT", "BLOOMX_SJIT_MARK", "BLOOMX_SJIT_STATS"):
        env.pop(k, None)
    if env_extra:
        env.update(env_extra)
    try:
        p = subprocess.run([binary, path], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, env=env, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return "timeout", b"", b""


def split_stats(stderr):
    """Return (stats_dict_or_None, stderr_without_stats_line)."""
    m = STATS_RE.search(stderr)
    if not m:
        return None, stderr
    vals = [int(x) for x in m.groups()]
    d = dict(zip(("entries", "native", "deopt", "errors", "declined",
                  "compiled"), vals))
    return d, stderr[:m.start()] + stderr[m.end():]


def check_relation(st):
    if st is None:
        return False
    return st["entries"] == (st["native"] + st["errors"] + st["deopt"]
                             + st["declined"])


def run_program(src, binary, vmonly, sjit_env="1", timeout=20):
    """Write src to a temp file; run VM-only and the SJIT-enabled build.

    Returns dict with keys ok, detail, vm, sj, stats, vmdata.
    """
    with tempfile.NamedTemporaryFile("w", suffix=".bx", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        vm = run_bin(vmonly, path, timeout=timeout)
        sj = run_bin(binary, path, {"BLOOMX_SJIT": sjit_env,
                                    "BLOOMX_SJIT_STATS": "1"},
                     timeout=timeout)
        stats, sj_err = split_stats(sj[2])
    finally:
        os.unlink(path)
    ok = True
    detail = []
    if vm[0] != sj[0]:
        ok = False
        detail.append("rc vm=%r sjit=%r" % (vm[0], sj[0]))
    if vm[1] != sj[1]:
        ok = False
        detail.append("stdout differs:\n--- vm\n%s\n--- sjit\n%s" %
                      (vm[1].decode("utf-8", "replace"),
                       sj[1].decode("utf-8", "replace")))
    if vm[2] != sj_err:
        ok = False
        detail.append("stderr differs:\n--- vm\n%s\n--- sjit\n%s" %
                      (vm[2].decode("utf-8", "replace"),
                       sj_err.decode("utf-8", "replace")))
    if not check_relation(stats):
        ok = False
        detail.append("stats relation broken: %r" % (stats,))
    return {"ok": ok, "detail": "\n".join(detail), "vm": vm, "sj": sj,
            "stats": stats, "vmerr": vm[2], "sjerr": sj_err}
