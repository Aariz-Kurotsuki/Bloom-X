#!/usr/bin/env python3
"""bxcache_test.py — end-to-end CLI tests for the compiled-program cache.

Usage: python3 tools/bxcache_test.py ./bloomx

Checks:
  - first run misses and saves a .bxc entry; second run hits; output identical
  - --no-cache and BLOOMX_NO_CACHE=1 neither read nor write cache files
  - editing the source invalidates the entry (even at the same byte length)
  - syntax errors never create a cache entry; stderr matches a no-cache run
  - compile errors (E200) are byte-identical on miss and on hit
  - --check parity, and --debug disassembly is byte-identical hit vs miss
  - corrupt / truncated / empty / version-bumped entries fall back to a
    normal parse, then get rewritten so the next run hits
  - default cache directory $HOME/.cache/bloomx and $XDG_CACHE_HOME override
  - imported modules are cached individually (module edit = module miss only)
  - identical basenames in different directories get separate entries
  - -e evaluation never touches the cache
"""
import os
import shutil
import subprocess
import sys
import tempfile

BIN = None
PASS = 0
FAIL = 0


def check(cond, msg):
    global PASS, FAIL
    if cond:
        PASS += 1
    else:
        FAIL += 1
        print("FAIL: " + msg)


def base_env(extra=None):
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "XDG_CACHE_HOME", "BLOOMX_HISTORY_FILE"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if extra:
        env.update(extra)
    return env


def run(args, env=None, cwd=None):
    p = subprocess.run([BIN] + args, env=env, cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout.decode("utf-8", "replace"), \
        p.stderr.decode("utf-8", "replace")


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


def bxc_files(d):
    if not os.path.isdir(d):
        return []
    return sorted(f for f in os.listdir(d) if f.endswith(".bxc"))


def bxcache_lines(err):
    return [l for l in err.splitlines() if l.startswith("bxcache:")]


def count_kind(err, kind):
    return sum(1 for l in bxcache_lines(err) if l.startswith("bxcache: %s " % kind))


HELLO = ("letx total: 0\n"
         "cycle 5: [\n"
         "    total = total + 3\n"
         "]\n"
         "write(total)\n")

RICH = (
    "func add(a: int, b: int = 2) -> int: [ <~ a + b ]\n"
    "func greet(name: str) -> str: [\n"
    "    <~ \"Hello, \" + name\n"
    "]\n"
    "letx acc: 0\n"
    "letx words: /[\"a\", \"b\", \"c\"]\n"
    "cycle each w in words: [\n"
    "    acc = add(acc, str.len(w))\n"
    "]\n"
    "cycle while acc <| 12: [ acc = add(acc, 1) ]\n"
    "letx m: #{\"k\": add(3, 4), \"s\": greet(\"x\")}\n"
    "write(m[\"k\"])\n"
    "write(m[\"s\"])\n"
    "write(acc)\n"
)


def test_basic_hit_miss(root):
    work = os.path.join(root, "basic")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "hello.bx")
    write(script, HELLO)

    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run([script], env)
    check(rc == 0 and out == "15\n", "first run output/rc")
    check(count_kind(err, "miss") == 1, "first run is a miss")
    check(count_kind(err, "saved") == 1, "first run saves an entry")
    files = bxc_files(cdir)
    check(len(files) == 1, "exactly one .bxc file after first run")
    check(not any(".tmp." in f for f in os.listdir(cdir)), "no temp files left")

    rc, out, err = run([script], env)
    check(rc == 0 and out == "15\n", "second run output/rc")
    check(count_kind(err, "hit") == 1 and count_kind(err, "miss") == 0,
          "second run is a hit")
    check(count_kind(err, "saved") == 0, "hit does not rewrite")

    # No debug env → no bxcache chatter on stderr.
    rc, out, err = run([script], base_env({"BLOOMX_CACHE_DIR": cdir}))
    check(rc == 0 and out == "15\n" and err == "", "silent without debug env")

    # --no-cache neither reads nor writes.
    cdir2 = os.path.join(work, "cache_nocache")
    nenv = base_env({"BLOOMX_CACHE_DIR": cdir2, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run(["--no-cache", script], nenv)
    check(rc == 0 and out == "15\n", "--no-cache output/rc")
    check(bxcache_lines(err) == [], "--no-cache emits no cache lines")
    check(os.listdir(cdir2) == [] if os.path.isdir(cdir2) else True,
          "--no-cache creates no cache files")

    # BLOOMX_NO_CACHE=1 behaves the same; =0 keeps the cache on.
    nenv = base_env({"BLOOMX_CACHE_DIR": cdir2, "BLOOMX_CACHE_DEBUG": "1",
                     "BLOOMX_NO_CACHE": "1"})
    rc, out, err = run([script], nenv)
    check(rc == 0 and out == "15\n" and bxcache_lines(err) == [],
          "BLOOMX_NO_CACHE=1 disables cache")
    check(not os.path.exists(cdir2) or os.listdir(cdir2) == [],
          "BLOOMX_NO_CACHE=1 creates no cache files")

    nenv = base_env({"BLOOMX_CACHE_DIR": cdir2, "BLOOMX_CACHE_DEBUG": "1",
                     "BLOOMX_NO_CACHE": "0"})
    rc, out, err = run([script], nenv)
    check(count_kind(err, "miss") == 1 and count_kind(err, "saved") == 1,
          "BLOOMX_NO_CACHE=0 keeps the cache on")
    # --no-cache still wins over BLOOMX_NO_CACHE=0.
    rc, out, err = run(["--no-cache", script], nenv)
    check(bxcache_lines(err) == [], "--no-cache wins over env")


def test_invalidation(root):
    work = os.path.join(root, "inval")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "prog.bx")
    write(script, HELLO)
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    run([script], env)

    # Same length, different content (3 -> 4: output 20 instead of 15).
    write(script, HELLO.replace("total + 3", "total + 4"))
    rc, out, err = run([script], env)
    check(rc == 0 and out == "20\n", "edited program output")
    check(count_kind(err, "miss") == 1 and count_kind(err, "saved") == 1,
          "same-length edit is a miss")
    check(len(bxc_files(cdir)) == 1, "edit overwrites the same entry")

    # Comment only: content hash changes, output does not.
    write(script, "// trailing comment\n" + HELLO)
    rc, out, err = run([script], env)
    check(rc == 0 and out == "15\n" and count_kind(err, "miss") == 1,
          "comment-only edit is a miss")
    rc, out, err = run([script], env)
    check(count_kind(err, "hit") == 1, "hit after comment edit saved")

    # Editing back restores a miss; the old bytes no longer match.
    write(script, HELLO)
    rc, out, err = run([script], env)
    check(count_kind(err, "miss") == 1, "reverting the edit is a miss again")


def test_syntax_error(root):
    work = os.path.join(root, "syntax")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "bad.bx")
    write(script, "letx x:\n")
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run([script], env)
    check(rc != 0, "syntax error exits non-zero")
    check(bxc_files(cdir) == [], "syntax error writes no cache entry")
    check(count_kind(err, "saved") == 0, "syntax error does not report saved")

    rc2, out_nc, err_nc = run(["--no-cache", script],
                              base_env({"BLOOMX_CACHE_DIR": cdir}))
    rc3, out_plain, err_plain = run([script],
                                    base_env({"BLOOMX_CACHE_DIR": cdir}))
    check(rc == rc2 == rc3, "syntax error rc stable")
    check(strip_cache(err_nc) == strip_cache(err) == strip_cache(err_plain),
          "syntax error stderr matches no-cache run")


def strip_cache(err):
    return "\n".join(l for l in err.splitlines() if not l.startswith("bxcache:"))


def test_compile_error_parity(root):
    work = os.path.join(root, "compile_err")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "e200.bx")
    write(script, "write(nope)\n")

    rc_nc, out_nc, err_nc = run(["--no-cache", script],
                                base_env({"BLOOMX_CACHE_DIR": cdir}))
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc1, out1, err1 = run([script], env)
    check(count_kind(err1, "miss") == 1 and count_kind(err1, "saved") == 1,
          "compile-error script still caches its parsed AST")
    check(len(bxc_files(cdir)) == 1, "compile-error script wrote an entry")
    rc2, out2, err2 = run([script], env)
    check(count_kind(err2, "hit") == 1, "second run of compile-error script hits")
    check(rc_nc == rc1 == rc2 and rc1 != 0, "compile error rc identical")
    check(out_nc == out1 == out2, "compile error stdout identical")
    check(strip_cache(err_nc) == strip_cache(err1) == strip_cache(err2),
          "compile error stderr identical miss vs hit vs no-cache")
    check("E200" in err2, "E200 present on hit")


def test_check_parity(root):
    work = os.path.join(root, "check")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "prog.bx")
    write(script, HELLO)
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc_nc, out_nc, err_nc = run(["--no-cache", "--check", script],
                                base_env({"BLOOMX_CACHE_DIR": cdir}))
    rc1, out1, err1 = run(["--check", script], env)
    rc2, out2, err2 = run(["--check", script], env)
    check(rc_nc == rc1 == rc2 == 0, "--check rc")
    check(out_nc == out1 == out2 == script + ": ok\n",
          "--check stdout is '<path>: ok' in every mode")
    check(strip_cache(err_nc) == strip_cache(err1) == strip_cache(err2) == "",
          "--check stderr empty and equal")
    check(count_kind(err1, "miss") == 1, "--check fills the cache on miss")
    check(count_kind(err2, "hit") == 1, "--check hits on second run")


def test_debug_disasm_parity(root):
    work = os.path.join(root, "debug")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "rich.bx")
    write(script, RICH)
    rc_nc, out_nc, err_nc = run(["--no-cache", "--debug", script],
                                base_env({"BLOOMX_CACHE_DIR": cdir}))
    check(rc_nc == 0, "rich program runs with --no-cache")
    env = base_env({"BLOOMX_CACHE_DIR": cdir})
    rc1, out1, err1 = run(["--debug", script], env)     # miss → parse → save
    rc2, out2, err2 = run(["--debug", script], env)     # hit → load AST
    check(rc1 == 0 and rc2 == 0, "rich program rc")
    check(out_nc == out1 == out2, "rich stdout identical")
    check("bxcache:" not in err1, "no bxcache lines without debug env")
    check(err_nc == err1 == err2, "--debug disassembly identical no-cache/miss/hit")
    check(len(err_nc) > 100, "--debug produced disassembly")


def test_corrupt_fallback(root):
    work = os.path.join(root, "corrupt")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    script = os.path.join(work, "prog.bx")
    write(script, HELLO)
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    run([script], env)      # miss + save
    rc, out, err = run([script], env)
    check(count_kind(err, "hit") == 1, "baseline hit before corruption")

    files = bxc_files(cdir)
    check(len(files) == 1, "one cache file to corrupt")
    path = os.path.join(cdir, files[0])
    with open(path, "rb") as f:
        good = f.read()
    check(good[:4] == b"BXBX", "cache file starts with magic")

    variants = [
        ("empty", b""),
        ("magic only", good[:4]),
        ("short header", good[:24]),
        ("truncated payload", good[:len(good) - 5]),
        ("flipped payload byte", good[:len(good) - 10] +
         bytes([good[len(good) - 10] ^ 0x5A]) + good[len(good) - 9:]),
        ("flipped header byte", good[:20] + bytes([good[20] ^ 0xFF]) + good[21:]),
        ("format version bump", good[:4] + bytes([(good[4] + 1) & 0xFF]) + good[5:8] + good[8:]),
        ("garbage", bytes((i * 37 + 11) & 0xFF for i in range(97))),
        ("trailing junk", good + b"junk"),
    ]
    for name, data in variants:
        with open(path, "wb") as f:
            f.write(data)
        rc, out, err = run([script], env)
        check(rc == 0 and out == "15\n", "%s: run still works" % name)
        check(count_kind(err, "miss") == 1, "%s: reported as miss" % name)
        check(count_kind(err, "saved") == 1, "%s: rewritten" % name)
        with open(path, "rb") as f:
            now = f.read()
        check(now == good, "%s: rewritten cache is byte-identical" % name)
        rc, out, err = run([script], env)
        check(rc == 0 and out == "15\n" and count_kind(err, "hit") == 1,
              "%s: next run hits" % name)

    # Read-only cache directory: miss must still run the program silently.
    os.chmod(path, 0o400)
    rc, out, err = run([script], base_env({"BLOOMX_CACHE_DIR": cdir}))
    check(rc == 0 and out == "15\n" and err == "",
          "read-only entry never breaks the run")
    os.chmod(path, 0o600)


def test_default_dirs(root):
    work = os.path.join(root, "dirs")
    home = os.path.join(work, "home")
    script = os.path.join(work, "prog.bx")
    os.makedirs(home)
    write(script, HELLO)

    # $HOME/.cache/bloomx when nothing else is set.
    env = base_env({"HOME": home, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run([script], env)
    d = os.path.join(home, ".cache", "bloomx")
    check(rc == 0 and out == "15\n", "default dir run")
    check(len(bxc_files(d)) == 1, "entry created in $HOME/.cache/bloomx")
    rc, out, err = run([script], env)
    check(count_kind(err, "hit") == 1, "second run hits default dir")

    # $XDG_CACHE_HOME/bloomx wins over $HOME/.cache.
    xdg = os.path.join(work, "xdg")
    env = base_env({"HOME": home, "XDG_CACHE_HOME": xdg,
                    "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run([script], env)
    check(count_kind(err, "miss") == 1, "xdg dir starts empty")
    check(len(bxc_files(os.path.join(xdg, "bloomx"))) == 1,
          "entry created in $XDG_CACHE_HOME/bloomx")
    rc, out, err = run([script], env)
    check(count_kind(err, "hit") == 1, "second run hits xdg dir")

    # BLOOMX_CACHE_DIR wins over both.
    cdir = os.path.join(work, "explicit")
    env = base_env({"HOME": home, "XDG_CACHE_HOME": xdg,
                    "BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run([script], env)
    check(count_kind(err, "miss") == 1 and len(bxc_files(cdir)) == 1,
          "explicit BLOOMX_CACHE_DIR wins")
    check(len(bxc_files(os.path.join(xdg, "bloomx"))) == 1,
          "xdg dir untouched by explicit dir")


def test_module_cache(root):
    work = os.path.join(root, "mods")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    mod = os.path.join(work, "mod.bx")
    main_src = os.path.join(work, "main.bx")
    write(mod, "letx base: 10\nfunc bump(x: int) -> int: [ <~ x + base ]\n")
    write(main_src, 'resonate bump, base from "mod.bx"\nwrite(bump(5))\n')
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})

    rc, out, err = run([main_src], env, cwd=work)
    check(rc == 0 and out == "15\n", "module program first run")
    check(count_kind(err, "miss") == 2, "main and module both miss first")
    check(count_kind(err, "saved") == 2, "main and module both saved")
    check(len(bxc_files(cdir)) == 2, "two cache entries for main + module")

    rc, out, err = run([main_src], env, cwd=work)
    check(rc == 0 and out == "15\n", "module program second run")
    check(count_kind(err, "hit") == 2 and count_kind(err, "miss") == 0,
          "main and module both hit")

    # Edit the module: main still hits, module misses alone.
    write(mod, "letx base: 20\nfunc bump(x: int) -> int: [ <~ x + base ]\n")
    rc, out, err = run([main_src], env, cwd=work)
    check(rc == 0 and out == "25\n", "edited module output")
    check(count_kind(err, "hit") == 1, "main still hits after module edit")
    check(count_kind(err, "miss") == 1, "module misses after edit")
    check(count_kind(err, "saved") == 1 and len(bxc_files(cdir)) == 2,
          "module entry rewritten in place")

    # Edit the main script: main misses, module stays a hit.
    write(main_src, 'resonate bump, base from "mod.bx"\nwrite(bump(7))\n')
    rc, out, err = run([main_src], env, cwd=work)
    check(rc == 0 and out == "27\n", "edited main output")
    check(count_kind(err, "hit") == 1 and count_kind(err, "miss") == 1,
          "main edit: main miss, module hit")

    # --no-cache skips module caching too.
    cdir2 = os.path.join(work, "cache_off")
    nenv = base_env({"BLOOMX_CACHE_DIR": cdir2, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run(["--no-cache", main_src], nenv, cwd=work)
    check(rc == 0 and out == "27\n" and bxcache_lines(err) == [] and
          (not os.path.exists(cdir2) or os.listdir(cdir2) == []),
          "--no-cache skips module cache as well")


def test_distinct_dirs(root):
    work = os.path.join(root, "distinct")
    cdir = os.path.join(work, "cache")
    d1 = os.path.join(work, "a")
    d2 = os.path.join(work, "b")
    os.makedirs(d1)
    os.makedirs(d2)
    s1 = os.path.join(d1, "same.bx")
    s2 = os.path.join(d2, "same.bx")
    write(s1, "write(1)\n")
    write(s2, "write(2)\n")
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc1, o1, _ = run([s1], env)
    rc2, o2, e2 = run([s2], env)
    check(rc1 == 0 and rc2 == 0 and o1 == "1\n" and o2 == "2\n",
          "same basename in different dirs stays separate")
    check(count_kind(e2, "miss") == 1, "second dir is a fresh miss")
    check(len(bxc_files(cdir)) == 2, "two entries for two directories")
    rc, o1, e1 = run([s1], env)
    rc, o2, e2 = run([s2], env)
    check(o1 == "1\n" and o2 == "2\n" and count_kind(e1, "hit") == 1 and
          count_kind(e2, "hit") == 1, "both directories hit with their own entry")

    # Symlink to the same file shares the entry via realpath canonicalization.
    link = os.path.join(work, "link.bx")
    os.symlink(s1, link)
    rc, o, e = run([link], env)
    check(rc == 0 and o == "1\n" and count_kind(e, "hit") == 1,
          "symlink resolves to the same cache entry")


def test_eval_untouched(root):
    work = os.path.join(root, "eval")
    cdir = os.path.join(work, "cache")
    os.makedirs(work)
    env = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
    rc, out, err = run(["-e", "write(1 + 1)"], env)
    check(rc == 0 and out == "2\n", "-e still evaluates")
    check(bxcache_lines(err) == [], "-e emits no cache lines")
    check(not os.path.exists(cdir) or os.listdir(cdir) == [],
          "-e writes no cache files")


def main():
    global BIN
    if len(sys.argv) < 2:
        print("usage: python3 tools/bxcache_test.py ./bloomx")
        return 2
    BIN = os.path.abspath(sys.argv[1])
    root = tempfile.mkdtemp(prefix="bxcache_cli_")
    try:
        for fn in (test_basic_hit_miss, test_invalidation, test_syntax_error,
                   test_compile_error_parity, test_check_parity,
                   test_debug_disasm_parity, test_corrupt_fallback,
                   test_default_dirs, test_module_cache, test_distinct_dirs,
                   test_eval_untouched):
            try:
                fn(root)
            except Exception as e:  # keep going so one crash shows all failures
                global FAIL
                FAIL += 1
                print("ERROR in %s: %r" % (fn.__name__, e))
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("bxcache_test.py: %d passed, %d failed" % (PASS, FAIL))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
