/*
 * tools/embedbench/bench_lua.c — Lua 5.4 driver for the cross-language
 * embedding benchmark (see tools/embedbench/run.sh).
 *
 * Same workloads as bench_bloomx.c through Lua's C API: functions looked up
 * by global name every call (lua_getglobal), arguments pushed, results read
 * with lua_tointeger / lua_tolstring, a C function registered as a Lua global
 * for the script → C workload, and a pure Lua loop for engine speed.
 *
 * Prints (one per line):  CALL_ADD / CALL_NOP / CALL_JOIN / CALL_CB /
 *   GET_INT / SET_INT / LOOP / STARTUP  <iters> <seconds>   and  CHECK <0|1>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* host_add1(x) -> x + 1, the C function the script calls in CALL_CB */
static int l_add1(lua_State *L) {
    lua_Integer x = luaL_checkinteger(L, 1);
    lua_pushinteger(L, x + 1);
    return 1;
}

static const char *SRC =
    "g = 0\n"
    "function add(a, b) return a + b end\n"
    "function nop() return 1 end\n"
    "function cat2(a, b) return a .. b end\n"
    "function via_host(x) return host_add1(x) end\n"
    "function loop_sum(n) local s = 0 for i = 0, n - 1 do s = s + i end return s end\n";

static void die(lua_State *L, const char *what) {
    fprintf(stderr, "lua: %s failed: %s\n", what, lua_tostring(L, -1));
    exit(1);
}

static void setup_state(lua_State *L) {
    luaL_openlibs(L);
    lua_pushcfunction(L, l_add1);
    lua_setglobal(L, "host_add1");
    if (luaL_loadstring(L, SRC) != LUA_OK) die(L, "load");
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) die(L, "run");
}

int main(void) {
    const long N       = 1000000;
    const long N_JOIN  = 300000;
    const long N_LOOP  = 1000000;
    const int  N_START = 20;
    int ok = 1;

    /* ── startup: new state + libs + register + load + run, then close ── */
    double t0 = now_s();
    for (int k = 0; k < N_START; k++) {
        lua_State *tmp = luaL_newstate();
        if (!tmp) { printf("luaL_newstate failed\n"); return 1; }
        setup_state(tmp);
        lua_close(tmp);
    }
    double t_startup = now_s() - t0;

    lua_State *L = luaL_newstate();
    if (!L) { printf("luaL_newstate failed\n"); return 1; }
    setup_state(L);

    lua_Integer sum = 0;

    /* ── CALL_ADD ── */
    for (int i = 0; i < 1000; i++) {
        lua_getglobal(L, "add");
        lua_pushinteger(L, i);
        lua_pushinteger(L, 1);
        if (lua_pcall(L, 2, 1, 0) != LUA_OK) die(L, "add");
        lua_pop(L, 1);
    }
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        lua_getglobal(L, "add");
        lua_pushinteger(L, i);
        lua_pushinteger(L, 1);
        if (lua_pcall(L, 2, 1, 0) != LUA_OK) { ok = 0; break; }
        sum += lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    double t_add = now_s() - t0;
    if (sum != (lua_Integer)N * (N + 1) / 2) ok = 0;

    /* ── CALL_NOP ── */
    sum = 0;
    for (int i = 0; i < 1000; i++) {
        lua_getglobal(L, "nop");
        if (lua_pcall(L, 0, 1, 0) != LUA_OK) die(L, "nop");
        lua_pop(L, 1);
    }
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        lua_getglobal(L, "nop");
        if (lua_pcall(L, 0, 1, 0) != LUA_OK) { ok = 0; break; }
        sum += lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    double t_nop = now_s() - t0;
    if (sum != N) ok = 0;

    /* ── CALL_JOIN: result is a Lua string; checked through a borrowed pointer ── */
    long good = 0;
    t0 = now_s();
    for (long i = 0; i < N_JOIN; i++) {
        lua_getglobal(L, "cat2");
        lua_pushstring(L, "hello ");
        lua_pushstring(L, "world");
        if (lua_pcall(L, 2, 1, 0) != LUA_OK) { ok = 0; break; }
        size_t len = 0;
        const char *s = lua_tolstring(L, -1, &len);
        if (s && len == 11 && memcmp(s, "hello world", 11) == 0) good++;
        lua_pop(L, 1);
    }
    double t_join = now_s() - t0;
    if (good != N_JOIN) ok = 0;

    /* ── CALL_CB: via_host(x) calls the C function registered as host_add1 ── */
    sum = 0;
    for (int i = 0; i < 1000; i++) {
        lua_getglobal(L, "via_host");
        lua_pushinteger(L, i);
        if (lua_pcall(L, 1, 1, 0) != LUA_OK) die(L, "via_host");
        lua_pop(L, 1);
    }
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        lua_getglobal(L, "via_host");
        lua_pushinteger(L, i);
        if (lua_pcall(L, 1, 1, 0) != LUA_OK) { ok = 0; break; }
        sum += lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    double t_cb = now_s() - t0;
    if (sum != (lua_Integer)N * (N + 1) / 2) ok = 0;

    /* ── GET_INT ── */
    lua_pushinteger(L, 12345);
    lua_setglobal(L, "g");
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        lua_getglobal(L, "g");
        sum += lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    double t_get = now_s() - t0;
    if (sum != 12345LL * N) ok = 0;

    /* ── SET_INT ── */
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        lua_pushinteger(L, i);
        lua_setglobal(L, "g");
    }
    double t_set = now_s() - t0;
    lua_getglobal(L, "g");
    if (lua_tointeger(L, -1) != N - 1) ok = 0;
    lua_pop(L, 1);

    /* ── LOOP: pure Lua loop, sum of 0..N-1 ── */
    t0 = now_s();
    lua_getglobal(L, "loop_sum");
    lua_pushinteger(L, N_LOOP);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) { ok = 0; lua_pop(L, 1); }
    double t_loop = now_s() - t0;
    if (lua_tointeger(L, -1) != (lua_Integer)N_LOOP * (N_LOOP - 1) / 2) ok = 0;
    lua_pop(L, 1);

    printf("CALL_ADD %ld %.6f\n", N, t_add);
    printf("CALL_NOP %ld %.6f\n", N, t_nop);
    printf("CALL_JOIN %ld %.6f\n", N_JOIN, t_join);
    printf("CALL_CB %ld %.6f\n", N, t_cb);
    printf("GET_INT %ld %.6f\n", N, t_get);
    printf("SET_INT %ld %.6f\n", N, t_set);
    printf("LOOP %ld %.6f\n", N_LOOP, t_loop);
    printf("STARTUP %d %.6f\n", N_START, t_startup);
    printf("CHECK %d\n", ok);

    lua_close(L);
    return ok ? 0 : 1;
}
