/*
 * tools/embedbench/bench_python.c — CPython 3.11 driver for the cross-language
 * embedding benchmark (see tools/embedbench/run.sh).
 *
 * Same workloads as bench_bloomx.c through the CPython C API: the script runs
 * with its globals in a dict; functions are fetched from that dict by name
 * every call and invoked with PyObject_Vectorcall (the fast call protocol);
 * the C function is a METH_O PyCFunction stored in the same globals; the pure
 * Python loop measures the engine alone.  Integer arguments/results are
 * PyLong objects (created / freed per call, as any embedder must).  Strings
 * for the CALL_JOIN arguments are created once and reused (vectorcall borrows
 * its arguments), the result is read with PyUnicode_AsUTF8.
 *
 * Prints (one per line):  CALL_ADD / CALL_NOP / CALL_JOIN / CALL_CB /
 *   GET_INT / SET_INT / LOOP / STARTUP  <iters> <seconds>   and  CHECK <0|1>
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* host_add1(x) -> x + 1, the C function the script calls in CALL_CB */
static PyObject *h_add1(PyObject *self, PyObject *arg) {
    (void)self;
    long long x = PyLong_AsLongLong(arg);
    if (x == -1 && PyErr_Occurred()) return NULL;
    return PyLong_FromLongLong(x + 1);
}
static PyMethodDef h_add1_def = { "host_add1", h_add1, METH_O, NULL };

static const char *SRC =
    "g = 0\n"
    "def add(a, b):\n"
    "    return a + b\n"
    "def nop():\n"
    "    return 1\n"
    "def cat2(a, b):\n"
    "    return a + b\n"
    "def via_host(x):\n"
    "    return host_add1(x)\n"
    "def loop_sum(n):\n"
    "    s = 0\n"
    "    for i in range(n):\n"
    "        s += i\n"
    "    return s\n";

static long long as_ll(PyObject *o) {
    long long v = PyLong_AsLongLong(o);
    if (v == -1 && PyErr_Occurred()) { PyErr_Print(); exit(1); }
    return v;
}

int main(void) {
    const long N       = 1000000;
    const long N_JOIN  = 300000;
    const long N_LOOP  = 1000000;
    int ok = 1;

    /* ── STARTUP: interpreter + builtins + script + host function ── */
    double t0 = now_s();
    Py_Initialize();
    PyObject *globals = PyDict_New();
    PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins());
    PyObject *hfn = PyCFunction_New(&h_add1_def, NULL);
    PyDict_SetItemString(globals, "host_add1", hfn);
    Py_DECREF(hfn);
    PyObject *loaded = PyRun_String(SRC, Py_file_input, globals, globals);
    if (!loaded) { PyErr_Print(); return 1; }
    Py_DECREF(loaded);
    double t_startup = now_s() - t0;

    long long sum = 0;
    PyObject *fn, *res;
    PyObject *one = PyLong_FromLong(1);
    /* Keys for the per-call name lookups (equivalent of lua_getglobal /
       bloomx_call's name argument / JS_GetPropertyStr). */
    PyObject *k_add  = PyUnicode_FromString("add");
    PyObject *k_nop  = PyUnicode_FromString("nop");
    PyObject *k_cat2 = PyUnicode_FromString("cat2");
    PyObject *k_via  = PyUnicode_FromString("via_host");
    PyObject *k_g    = PyUnicode_FromString("g");

    /* ── CALL_ADD ── */
    for (int i = 0; i < 1000; i++) {
        fn = PyDict_GetItemWithError(globals, k_add);   /* borrowed */
        PyObject *a[2] = { PyLong_FromLong(i), one };
        if (!fn) { PyErr_Print(); return 1; }
        res = PyObject_Vectorcall(fn, a, 2, NULL);
        Py_DECREF(a[0]);
        if (!res) { PyErr_Print(); return 1; }
        Py_DECREF(res);
    }
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        PyObject *a[2];
        fn = PyDict_GetItemWithError(globals, k_add);   /* name lookup every call */
        a[0] = PyLong_FromLongLong(i);
        a[1] = one;
        res = fn ? PyObject_Vectorcall(fn, a, 2, NULL) : NULL;
        Py_DECREF(a[0]);
        if (!res) { ok = 0; PyErr_Clear(); break; }
        sum += as_ll(res);
        Py_DECREF(res);
    }
    double t_add = now_s() - t0;
    if (sum != (long long)N * (N + 1) / 2) ok = 0;

    /* ── CALL_NOP ── */
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        fn = PyDict_GetItemWithError(globals, k_nop);
        res = fn ? PyObject_Vectorcall(fn, NULL, 0, NULL) : NULL;
        if (!res) { ok = 0; PyErr_Clear(); break; }
        sum += as_ll(res);
        Py_DECREF(res);
    }
    double t_nop = now_s() - t0;
    if (sum != N) ok = 0;

    /* ── CALL_JOIN: str args reused, result read as borrowed UTF-8 ── */
    PyObject *sa = PyUnicode_FromString("hello ");
    PyObject *sb = PyUnicode_FromString("world");
    PyObject *stargs[2] = { sa, sb };
    long good = 0;
    t0 = now_s();
    for (long i = 0; i < N_JOIN; i++) {
        fn = PyDict_GetItemWithError(globals, k_cat2);
        res = fn ? PyObject_Vectorcall(fn, stargs, 2, NULL) : NULL;
        if (!res) { ok = 0; PyErr_Clear(); break; }
        const char *s = PyUnicode_AsUTF8(res);
        if (s && strcmp(s, "hello world") == 0) good++;
        Py_DECREF(res);
    }
    double t_join = now_s() - t0;
    if (good != N_JOIN) ok = 0;
    Py_DECREF(sa);
    Py_DECREF(sb);

    /* ── CALL_CB: via_host(x) calls the METH_O C function ── */
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        PyObject *a[1];
        fn = PyDict_GetItemWithError(globals, k_via);
        a[0] = PyLong_FromLongLong(i);
        res = fn ? PyObject_Vectorcall(fn, a, 1, NULL) : NULL;
        Py_DECREF(a[0]);
        if (!res) { ok = 0; PyErr_Clear(); break; }
        sum += as_ll(res);
        Py_DECREF(res);
    }
    double t_cb = now_s() - t0;
    if (sum != (long long)N * (N + 1) / 2) ok = 0;

    /* ── GET_INT ── */
    PyObject *v = PyLong_FromLong(12345);
    PyDict_SetItemString(globals, "g", v);
    Py_DECREF(v);
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        PyObject *g = PyDict_GetItemWithError(globals, k_g);   /* borrowed */
        sum += PyLong_AsLongLong(g);
    }
    double t_get = now_s() - t0;
    if (sum != 12345LL * N) ok = 0;

    /* ── SET_INT ── */
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        PyObject *g = PyLong_FromLongLong(i);
        PyDict_SetItem(globals, k_g, g);
        Py_DECREF(g);
    }
    double t_set = now_s() - t0;
    v = PyDict_GetItemString(globals, "g");
    if (as_ll(v) != N - 1) ok = 0;

    /* ── LOOP: pure Python loop, sum of 0..N-1 ── */
    fn = PyDict_GetItemString(globals, "loop_sum");
    PyObject *la[1];
    la[0] = PyLong_FromLongLong(N_LOOP);
    t0 = now_s();
    res = PyObject_Vectorcall(fn, la, 1, NULL);
    double t_loop = now_s() - t0;
    Py_DECREF(la[0]);
    if (!res) { ok = 0; PyErr_Clear(); res = PyLong_FromLong(0); }
    if (as_ll(res) != (long long)N_LOOP * (N_LOOP - 1) / 2) ok = 0;
    Py_DECREF(res);

    printf("CALL_ADD %ld %.6f\n", N, t_add);
    printf("CALL_NOP %ld %.6f\n", N, t_nop);
    printf("CALL_JOIN %ld %.6f\n", N_JOIN, t_join);
    printf("CALL_CB %ld %.6f\n", N, t_cb);
    printf("GET_INT %ld %.6f\n", N, t_get);
    printf("SET_INT %ld %.6f\n", N, t_set);
    printf("LOOP %ld %.6f\n", N_LOOP, t_loop);
    printf("STARTUP 1 %.6f\n", t_startup);
    printf("CHECK %d\n", ok);
    fflush(stdout);

    Py_DECREF(one);
    Py_DECREF(k_add); Py_DECREF(k_nop); Py_DECREF(k_cat2); Py_DECREF(k_via); Py_DECREF(k_g);
    Py_DECREF(globals);
    Py_Finalize();
    return ok ? 0 : 1;
}
