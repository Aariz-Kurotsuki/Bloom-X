#!/usr/bin/env bash
# tools/embedbench/run.sh — cross-language embedding benchmark.
#
# Every language runs the same workloads through its C embedding API, inside
# one process, timing only the calls (1000-iteration warm-up before each):
#
#   CALL_ADD   call add(int, int) -> int      (function looked up by name)
#   CALL_NOP   call nop() -> int
#   CALL_JOIN  call cat2(str, str) -> str     (string result read back)
#   CALL_CB    call via_host(x) -> x+1        (script calls a C function the
#                                              host registered, then returns)
#   GET_INT    read global int g
#   SET_INT    write global int g
#   LOOP       pure script loop, sum of 0..999999   (engine only, no boundary)
#   STARTUP    create runtime + register C fn + load script + teardown
#
# Drivers: bench_c.c (direct function-pointer calls, lower bound),
# bench_bloomx.c (libbloomx.a via embed.h), bench_lua.c (Lua 5.4.7),
# bench_python.c (CPython 3.11, PyObject_Vectorcall), bench_quickjs.c
# (QuickJS 2025-09-13).  Each driver prints "<METRIC> <iters> <seconds>" and
# "CHECK <1|0>"; every timed result is validated against the expected value.
#
# Dependencies (Lua, QuickJS, Python dev headers + shared lib) are fetched
# from pinned URLs into $BLOOMX_BENCH_DEPS (default ~/.cache/freecode-deps),
# outside the project tree, and built there when missing.  The Python dev
# packages are only extracted (dpkg-deb -x), never installed system-wide.
#
# Usage: tools/embedbench/run.sh [lang ...]
#   langs: c bloomx lua python quickjs   (default: all available)
#   env:   BLOOMX_BENCH_RUNS=3 (repetitions, median reported)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
DEPS="${BLOOMX_BENCH_DEPS:-$HOME/.cache/freecode-deps}"
WORK="${BLOOMX_BENCH_WORK:-$ROOT/build/embedbench}"
RUNS="${BLOOMX_BENCH_RUNS:-3}"

LUA_VER=5.4.7
QJS_VER=2025-09-13
PY_DEV_DEB=libpython3.11-dev_3.11.2-6+deb12u9_amd64.deb
PY_LIB_DEB=libpython3.11_3.11.2-6+deb12u9_amd64.deb

mkdir -p "$WORK" "$DEPS/lib"

# ── dependency bootstrap (pinned versions, all outside the project) ──────────

ensure_lua() {
    [ -f "$DEPS/lib/liblua.a" ] && [ -f "$DEPS/lua-$LUA_VER/include/lua.h" ] && return 0
    echo "fetching Lua $LUA_VER ..." >&2
    ( cd "$DEPS" && \
      curl -fsSL -o "lua-$LUA_VER.tar.gz" "https://www.lua.org/ftp/lua-$LUA_VER.tar.gz" && \
      rm -rf "lua-$LUA_VER" && tar xzf "lua-$LUA_VER.tar.gz" && \
      make -C "lua-$LUA_VER/src" a MYCFLAGS="-DLUA_USE_LINUX -O2" >/dev/null 2>&1 && \
      cp "lua-$LUA_VER/src/liblua.a" lib/ && \
      mkdir -p "lua-$LUA_VER/include" && \
      cp "lua-$LUA_VER/src/lua.h" "lua-$LUA_VER/src/luaconf.h" "lua-$LUA_VER/src/lualib.h" \
         "lua-$LUA_VER/src/lauxlib.h" "lua-$LUA_VER/src/lua.hpp" "lua-$LUA_VER/include/" ) || return 1
}

ensure_quickjs() {
    [ -f "$DEPS/lib/libquickjs.a" ] && [ -f "$DEPS/quickjs-$QJS_VER/include/quickjs.h" ] && return 0
    echo "fetching QuickJS $QJS_VER ..." >&2
    ( cd "$DEPS" && \
      curl -fsSL -o "quickjs-$QJS_VER.tar.xz" "https://bellard.org/quickjs/quickjs-$QJS_VER.tar.xz" && \
      rm -rf "quickjs-$QJS_VER" && tar xJf "quickjs-$QJS_VER.tar.xz" && \
      make -C "quickjs-$QJS_VER" -j2 libquickjs.a >/dev/null 2>&1 && \
      cp "quickjs-$QJS_VER/libquickjs.a" lib/ && \
      mkdir -p "quickjs-$QJS_VER/include" && \
      cp "quickjs-$QJS_VER/quickjs.h" "quickjs-$QJS_VER/quickjs-libc.h" "quickjs-$QJS_VER/include/" ) || return 1
}

ensure_python() {
    [ -f "$DEPS/pydev/root/usr/include/python3.11/Python.h" ] && \
    [ -f "$DEPS/pydev/root/usr/lib/x86_64-linux-gnu/libpython3.11.so" ] && return 0
    echo "fetching CPython 3.11 dev headers + shared library (Debian packages, extracted only) ..." >&2
    ( mkdir -p "$DEPS/pydev" && cd "$DEPS/pydev" && \
      curl -fsSL -o libpython3.11-dev.deb "http://security.debian.org/debian-security/pool/updates/main/p/python3.11/$PY_DEV_DEB" && \
      curl -fsSL -o libpython3.11.deb "http://security.debian.org/debian-security/pool/updates/main/p/python3.11/$PY_LIB_DEB" && \
      rm -rf root && mkdir root && \
      dpkg-deb -x libpython3.11-dev.deb root && dpkg-deb -x libpython3.11.deb root ) || return 1
}

# ── which languages ──────────────────────────────────────────────────────────

LANGS=()
if [ "$#" -gt 0 ]; then
    LANGS=("$@")
else
    LANGS=(c bloomx lua python quickjs)
fi

BUILT=()

build_c() {
    gcc -O2 -o "$WORK/bench_c" "$HERE/bench_c.c" || return 1
    BUILT+=(c)
}
build_bloomx() {
    make -C "$ROOT" -j2 libbloomx.a >/dev/null 2>&1 || return 1
    gcc -O2 -I"$ROOT/src" -o "$WORK/bench_bloomx" "$HERE/bench_bloomx.c" "$ROOT/libbloomx.a" -lm -ldl || return 1
    BUILT+=(bloomx)
}
build_lua() {
    ensure_lua || return 1
    gcc -O2 -I"$DEPS/lua-$LUA_VER/include" -o "$WORK/bench_lua" "$HERE/bench_lua.c" \
        "$DEPS/lib/liblua.a" -lm -ldl || return 1
    BUILT+=(lua)
}
build_python() {
    ensure_python || return 1
    PYR="$DEPS/pydev/root/usr"
    gcc -O2 -I"$PYR/include/python3.11" -I"$PYR/include" -o "$WORK/bench_python" "$HERE/bench_python.c" \
        -L"$PYR/lib/x86_64-linux-gnu" -Wl,-rpath,"$PYR/lib/x86_64-linux-gnu" \
        -lpython3.11 -lm -ldl -lpthread -lutil || return 1
    BUILT+=(python)
}
build_quickjs() {
    ensure_quickjs || return 1
    gcc -O2 -I"$DEPS/quickjs-$QJS_VER/include" -o "$WORK/bench_quickjs" "$HERE/bench_quickjs.c" \
        "$DEPS/lib/libquickjs.a" -lm -ldl -lpthread || return 1
    BUILT+=(quickjs)
}

for lang in "${LANGS[@]}"; do
    case "$lang" in
        c)       build_c       || echo "c: skipped (build failed)" ;;
        bloomx)  build_bloomx  || echo "bloomx: skipped (build failed)" ;;
        lua)     build_lua     || echo "lua: skipped (build failed)" ;;
        python)  build_python  || echo "python: skipped (build failed)" ;;
        quickjs) build_quickjs || echo "quickjs: skipped (build failed)" ;;
        *)       echo "unknown language '$lang' (c bloomx lua python quickjs)" ;;
    esac
done

# ── run each driver RUNS times; every run must print CHECK 1 ────────────────

RAN=()
for lang in "${BUILT[@]}"; do
    good=1
    for i in $(seq 1 "$RUNS"); do
        "$WORK/bench_$lang" > "$WORK/$lang.$i.log" 2> "$WORK/$lang.$i.err" || good=0
        grep -q '^CHECK 1' "$WORK/$lang.$i.log" 2>/dev/null || good=0
    done
    if [ "$good" != 1 ]; then
        echo "$lang: FAILED (result check or exit status) — see $WORK/$lang.*.log/.err"
        sed -n '1,5p' "$WORK/$lang.1.err" 2>/dev/null
        sed -n '1,12p' "$WORK/$lang.1.log" 2>/dev/null
        continue
    fi
    RAN+=("$lang")
done

if [ "${#RAN[@]}" -eq 0 ]; then
    echo "no language driver ran"
    exit 1
fi

# median of the per-run value for one metric
# mode: ns (per op) | ms (whole call) | startup (us per init)
metric() { # lang metric mode
    local lang="$1" key="$2" mode="$3" i
    for i in $(seq 1 "$RUNS"); do
        awk -v k="$key" -v mode="$mode" '
            $1 == k {
                if (mode == "ns")      printf "%.3f\n", $3 * 1e9 / $2
                else if (mode == "ms") printf "%.4f\n", $3 * 1e3
                else                   printf "%.3f\n", $3 * 1e6 / $2
            }' "$WORK/$lang.$i.log"
    done | sort -n | awk '{ a[NR] = $1 } END { if (NR > 0) print a[int((NR + 1) / 2)] }'
}

label_of() {
    case "$1" in
        c)       echo "C (direct)" ;;
        bloomx)  echo "BloomX" ;;
        lua)     echo "Lua 5.4" ;;
        python)  echo "Python 3.11" ;;
        quickjs) echo "QuickJS" ;;
        *)       echo "$1" ;;
    esac
}

# ── table ────────────────────────────────────────────────────────────────────

WIDTH=92
echo
echo "embedding boundary benchmark — median of $RUNS runs, $(nproc 2>/dev/null || echo '?') cores, $(uname -m), gcc -O2"
echo "each cell: cost of one operation measured on the C side of the boundary"
printf "%s\n" "$(printf '%.0s-' $(seq 1 "$WIDTH"))"

# header
printf "%-34s" "workload (unit)"
for lang in "${RAN[@]}"; do printf "%12s" "$(label_of "$lang")"; done
echo
printf "%s\n" "$(printf '%.0s-' $(seq 1 "$WIDTH"))"

row() { # title key mode unavailable_cell
    local title="$1" key="$2" mode="$3" na="${4:-}"
    printf "%-34s" "$title"
    for lang in "${RAN[@]}"; do
        local v
        if [ "$lang" = c ] && [ "$na" = "c" ]; then
            printf "%12s" "-"
            continue
        fi
        v="$(metric "$lang" "$key" "$mode")"
        if [ -z "$v" ]; then printf "%12s" "-"; else printf "%12.1f" "$v"; fi
    done
    echo
}

row "call add(int,int)->int    ns/call"  CALL_ADD  ns
row "call nop()->int           ns/call"  CALL_NOP  ns
row "call cat2(str,str)->str   ns/call"  CALL_JOIN ns
row "call script->C->script    ns/call"  CALL_CB   ns
row "read global int  (get)    ns/op"    GET_INT   ns
row "write global int (set)    ns/op"    SET_INT   ns c
row "  get, no memory budget   ns/op"    GET_INT_UNLIM ns
row "  set, no memory budget   ns/op"    SET_INT_UNLIM ns
row "script loop 1..1e6        ms"       LOOP      ms c
row "startup+load+teardown     us"       STARTUP   startup c
printf "%s\n" "$(printf '%.0s-' $(seq 1 "$WIDTH"))"
echo "notes: BloomX/C read-write globals are direct API calls; Lua/Python/QuickJS 'get g' is a"
echo "       name lookup (lua_getglobal / dict item / JS_GetPropertyStr).  All function calls"
echo "       look the function up by name on every call.  STARTUP for Python is interpreter init"
echo "       + load (no teardown, Py_Finalize excluded); others include teardown."
echo "       C direct = plain C function called through a volatile function pointer (lower bound)."
echo "       CALL_JOIN: BloomX copies the result string to the host buffer; Lua reads a borrowed"
echo "       pointer; Python reads cached UTF-8; QuickJS copies with JS_ToCStringLen."
echo "       Scripts and expected values: see the drivers next to this script."
echo
