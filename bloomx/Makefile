# ─── BloomX Makefile ─────────────────────────────────────────────────────────

CC      = gcc
TARGET  = bloomx
LSP_TARGET = bloomx-lsp
SRCDIR  = src
JIT_SRCS = $(SRCDIR)/jit/jit_mem.c $(SRCDIR)/jit/jit_x64.c $(SRCDIR)/jit/jit_site.c $(SRCDIR)/jit/jit_diag.c $(SRCDIR)/jit/jit_math.c $(SRCDIR)/jit/jit_callgraph.c $(SRCDIR)/jit/jit_runner.c $(SRCDIR)/jit/jit_loop_runner.c $(SRCDIR)/jit/jit_func_runner.c
SJIT_SRCS = $(SRCDIR)/sjit/sjit.c $(SRCDIR)/sjit/sjit_x64.c $(SRCDIR)/sjit/sjit_rt.c $(SRCDIR)/sjit/sjit_compile.c
SRCS    = $(SRCDIR)/main.c $(SRCDIR)/error.c $(SRCDIR)/lexer.c $(SRCDIR)/parser.c $(SRCDIR)/value.c $(SRCDIR)/env.c $(SRCDIR)/json.c $(SRCDIR)/net.c $(SRCDIR)/proc.c $(SRCDIR)/vm.c $(SRCDIR)/help.c $(SRCDIR)/repl_history.c $(SRCDIR)/bxcache.c $(SRCDIR)/ffi.c $(SRCDIR)/status.c $(SRCDIR)/tls_cleanup.c $(SRCDIR)/embed.c $(SRCDIR)/limit.c $(JIT_SRCS) $(SJIT_SRCS)
# Language server: the front end + VM sources without main.c, plus lsp.c.
LSP_SRCS = $(filter-out $(SRCDIR)/main.c,$(SRCS)) $(SRCDIR)/lsp.c
HDRS    = $(SRCDIR)/error.h $(SRCDIR)/bx_tls.h $(SRCDIR)/limit.h $(SRCDIR)/tls_cleanup.h $(SRCDIR)/lexer.h $(SRCDIR)/parser.h $(SRCDIR)/value.h $(SRCDIR)/env.h $(SRCDIR)/json.h $(SRCDIR)/json_backend.h $(SRCDIR)/net.h $(SRCDIR)/proc.h $(SRCDIR)/vm.h $(SRCDIR)/help.h $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_site.h $(SRCDIR)/jit/jit_diag.h $(SRCDIR)/jit/jit_math.h $(SRCDIR)/jit/jit_callgraph.h $(SRCDIR)/jit/jit_runner.h $(SRCDIR)/jit/jit_loop_runner.h $(SRCDIR)/jit/jit_func_runner.h $(SRCDIR)/sjit/sjit.h $(SRCDIR)/repl_history.h $(SRCDIR)/bxcache.h $(SRCDIR)/ffi.h $(SRCDIR)/status.h $(SRCDIR)/embed.h

# Release: full optimisation + link-time optimisation
CFLAGS_REL = -O3 -flto -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
             -Wno-unused-parameter -Wno-sign-compare

# Debug: no optimisation, address sanitiser, debug symbols
CFLAGS_DBG = -O0 -g -DDEBUG -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
             -fsanitize=address,undefined

CFLAGS ?= $(CFLAGS_REL)
SLOT_NOSLOT_BIN ?= /tmp/bx_slot_noslot

# Release binaries are linked statically when a static libc is available:
# this removes the dynamic loader from every process start (hello.bx drops
# from ~1.0 ms to ~0.73 ms, level with /bin/true).  `make STATIC=0` builds a
# dynamic binary for systems without libc.a.  glibc prints a linker note
# about getaddrinfo in static programs (it needs the runtime glibc's NSS
# libraries for hostname lookups; numeric addresses and localhost work).
STATIC ?= 1
REL_LDFLAGS = $(if $(filter 1,$(STATIC)),-static)

# ─── Targets ──────────────────────────────────────────────────────────────────

.PHONY: all debug run bench bench-jit bench-jit-handle bench-ffi bench-gate2 test test-cli test-diff test-slot-diff test-lsp test-jit clean help fuzz fuzz-json fuzz-net test-net bench-proc test-proc test-embed test-embed-asan embed-test-bin bench-embed embed-bench-bin fuzz-gcc fuzz-jit fuzz-loop-jit test-const-diff test-repl-history test-bxcache test-sjit-stage0 test-sjit-stage1 test-sjit-stage3 test-sjit-stage4 test-sjit-stage5 test-sjit-stage5b test-sjit-stage5c test-sjit-stage6b test-sjit-stage6c test-sjit-stage6d test-sjit-polish1 test-sjit-polish2 test-sjit-polish3 test-sjit-polish4 test-sjit-polish5 test-ffi-stage1 test-jit-ffi test-ffi-gate3a test-ffi-gfx test-ffi-fuzz bench-gfx bench-all shim

all: $(TARGET) $(LSP_TARGET)

$(TARGET): $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(REL_LDFLAGS) -o $@ $(SRCS) -lm -ldl -lpthread

$(LSP_TARGET): $(LSP_SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(REL_LDFLAGS) -o $@ $(LSP_SRCS) -lm -ldl -lpthread

# ─── Embedding experiment: libbloomx.a + C host test ─────────────────────────
# The library is the VM without main.c / lsp.c.  Every source is compiled to
# an object under build/embed (kept out of the source tree), archived into
# libbloomx.a, and linked into tools/embed_test.c.  `make test-embed` builds
# and runs the host test.
EMBED_LIB    = libbloomx.a
EMBED_OBJDIR = build/embed
# embed.c holds the BxValue/VM host-function helpers (bx_hostfn_*) that
# value.c/vm.c/ffi.c/help.c call, and limit.c holds the gated watchdog
# (P1).  Both are in SRCS so the CLI/LSP link them too; a CLI/LSP process
# never arms a limit, so the watchdog thread is never started there.
# The embed library is simply the VM without main.c.
EMBED_SRCS   = $(filter-out $(SRCDIR)/main.c,$(SRCS))
EMBED_OBJS   = $(patsubst $(SRCDIR)/%.c,$(EMBED_OBJDIR)/%.o,$(EMBED_SRCS))
EMBED_CFLAGS = -O2 -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
               -Wno-unused-parameter -Wno-sign-compare

$(EMBED_OBJDIR)/%.o: $(SRCDIR)/%.c $(HDRS) $(SRCDIR)/embed.h
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_CFLAGS) -c $< -o $@

$(EMBED_LIB): $(EMBED_OBJS)
	ar rcs $@ $(EMBED_OBJS)

embed-test-bin: $(EMBED_LIB) tools/embed_test.c tools/embed_threads_test.c tools/embed_limit_test.c tools/embed_abort_leak_test.c
	$(CC) $(EMBED_CFLAGS) -Isrc -o $(EMBED_OBJDIR)/embed_test tools/embed_test.c $(EMBED_LIB) -lm -ldl -lpthread
	$(CC) $(EMBED_CFLAGS) -Isrc -o $(EMBED_OBJDIR)/embed_threads_test tools/embed_threads_test.c $(EMBED_LIB) -lm -ldl -lpthread
	$(CC) $(EMBED_CFLAGS) -Isrc -o $(EMBED_OBJDIR)/embed_limit_test tools/embed_limit_test.c $(EMBED_LIB) -lm -ldl -lpthread
	$(CC) $(EMBED_CFLAGS) -Isrc -o $(EMBED_OBJDIR)/embed_abort_leak_test tools/embed_abort_leak_test.c $(EMBED_LIB) -lm -ldl -lpthread

# P2 gate: the plain embed tests plus the ThreadSanitizer build of the same
# tests and the two-thread / interleaving test (tools/embed_threads_test.c).
test-embed: embed-test-bin test-embed-tsan
	@BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_OBJDIR)/embed_test
	@BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_OBJDIR)/embed_threads_test
	@BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_OBJDIR)/embed_limit_test
	@BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_OBJDIR)/embed_abort_leak_test > $(EMBED_OBJDIR)/embed_abort_leak_test.log 2>&1; rc=$$?; tail -2 $(EMBED_OBJDIR)/embed_abort_leak_test.log; exit $$rc

# AddressSanitizer + UndefinedBehaviorSanitizer build of the library and the
# embed tests, LeakSanitizer on.  The abort-cleanup test (item B) is run one
# opcode case per process so a leak is attributed to that opcode; every case
# must exit 0 (no leaks, no ASan/UBSan report).  Objects live in
# build/embed_asan (incremental, outside the source tree).
EMBED_ASAN_OBJDIR = build/embed_asan
EMBED_ASAN_LIB    = $(EMBED_ASAN_OBJDIR)/libbloomx.a
EMBED_ASAN_CFLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
                    -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
                    -Wno-unused-parameter -Wno-sign-compare

$(EMBED_ASAN_OBJDIR)/%.o: $(SRCDIR)/%.c $(HDRS) $(SRCDIR)/embed.h
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_ASAN_CFLAGS) -c $< -o $@

$(EMBED_ASAN_LIB): $(patsubst $(SRCDIR)/%.c,$(EMBED_ASAN_OBJDIR)/%.o,$(EMBED_SRCS))
	ar rcs $@ $^

$(EMBED_ASAN_OBJDIR)/embed_test: $(EMBED_ASAN_LIB) tools/embed_test.c
	$(CC) $(EMBED_ASAN_CFLAGS) -Isrc -o $@ tools/embed_test.c $(EMBED_ASAN_LIB) -lm -ldl -lpthread

$(EMBED_ASAN_OBJDIR)/embed_threads_test: $(EMBED_ASAN_LIB) tools/embed_threads_test.c
	$(CC) $(EMBED_ASAN_CFLAGS) -Isrc -o $@ tools/embed_threads_test.c $(EMBED_ASAN_LIB) -lm -ldl -lpthread

$(EMBED_ASAN_OBJDIR)/embed_limit_test: $(EMBED_ASAN_LIB) tools/embed_limit_test.c
	$(CC) $(EMBED_ASAN_CFLAGS) -Isrc -o $@ tools/embed_limit_test.c $(EMBED_ASAN_LIB) -lm -ldl -lpthread

$(EMBED_ASAN_OBJDIR)/embed_abort_leak_test: $(EMBED_ASAN_LIB) tools/embed_abort_leak_test.c
	$(CC) $(EMBED_ASAN_CFLAGS) -Isrc -o $@ tools/embed_abort_leak_test.c $(EMBED_ASAN_LIB) -lm -ldl -lpthread

test-embed-asan: $(EMBED_ASAN_OBJDIR)/embed_abort_leak_test $(EMBED_ASAN_OBJDIR)/embed_test $(EMBED_ASAN_OBJDIR)/embed_threads_test $(EMBED_ASAN_OBJDIR)/embed_limit_test
	@echo "== ASan+UBSan (detect_leaks=1): abort-cleanup test, one opcode case per process"
	@set -e; B=false; \
	for c in str_upper str_lower str_split str_split_delim str_trim str_replace str_join str_repeat str_fmt read_file list_slice map_keys map_vals import str_conv map_merge index_assign index_assign_path index_assign_path_stack json_array json_object json_string json_string_escape json_nested jit_concat_loop jit_doubling_chain; do \
	    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 BLOOMX_STDLIB=$(CURDIR)/stdlib \
	        $(EMBED_ASAN_OBJDIR)/embed_abort_leak_test $$c > $(EMBED_ASAN_OBJDIR)/abort_$$c.log 2>&1 \
	        || { echo "FAILED: $$c (see $(EMBED_ASAN_OBJDIR)/abort_$$c.log)"; cat $(EMBED_ASAN_OBJDIR)/abort_$$c.log; B=true; }; \
	    grep -h '^PASS\|^FAIL' $(EMBED_ASAN_OBJDIR)/abort_$$c.log | head -1; \
	done; \
	if [ "$$B" = true ]; then echo "abort-cleanup test FAILED"; exit 1; fi; \
	if grep -l 'LeakSanitizer\|ERROR: AddressSanitizer\|runtime error:' $(EMBED_ASAN_OBJDIR)/abort_*.log 2>/dev/null; then echo "sanitizer report found"; exit 1; fi; \
	echo "abort-cleanup test: 26 cases clean (no leaks, no sanitizer report)"
	@echo "== ASan+UBSan (detect_leaks=1): embed_test + embed_threads_test + embed_limit_test"
	@ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_ASAN_OBJDIR)/embed_test > $(EMBED_ASAN_OBJDIR)/embed_test.log 2>&1; rc=$$?; tail -2 $(EMBED_ASAN_OBJDIR)/embed_test.log; exit $$rc
	@ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_ASAN_OBJDIR)/embed_threads_test > $(EMBED_ASAN_OBJDIR)/embed_threads_test.log 2>&1; rc=$$?; tail -2 $(EMBED_ASAN_OBJDIR)/embed_threads_test.log; exit $$rc
	@ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_ASAN_OBJDIR)/embed_limit_test > $(EMBED_ASAN_OBJDIR)/embed_limit_test.log 2>&1; rc=$$?; tail -2 $(EMBED_ASAN_OBJDIR)/embed_limit_test.log; exit $$rc

# ThreadSanitizer build of the library + embed tests.  Permanent gate item:
# `make test-embed` runs it.  Objects live in build/embed_tsan (incremental).
EMBED_TSAN_OBJDIR = build/embed_tsan
EMBED_TSAN_LIB    = $(EMBED_TSAN_OBJDIR)/libbloomx.a
EMBED_TSAN_CFLAGS = -O1 -g -fsanitize=thread -fno-omit-frame-pointer -Wall -Wextra -std=c99 \
                    -D_POSIX_C_SOURCE=200809L -Wno-unused-parameter -Wno-sign-compare

$(EMBED_TSAN_OBJDIR)/%.o: $(SRCDIR)/%.c $(HDRS) $(SRCDIR)/embed.h
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_TSAN_CFLAGS) -c $< -o $@

$(EMBED_TSAN_LIB): $(patsubst $(SRCDIR)/%.c,$(EMBED_TSAN_OBJDIR)/%.o,$(EMBED_SRCS))
	ar rcs $@ $^

$(EMBED_TSAN_OBJDIR)/embed_test: $(EMBED_TSAN_LIB) tools/embed_test.c
	$(CC) $(EMBED_TSAN_CFLAGS) -Isrc -o $@ tools/embed_test.c $(EMBED_TSAN_LIB) -lm -ldl -lpthread

$(EMBED_TSAN_OBJDIR)/embed_threads_test: $(EMBED_TSAN_LIB) tools/embed_threads_test.c
	$(CC) $(EMBED_TSAN_CFLAGS) -Isrc -o $@ tools/embed_threads_test.c $(EMBED_TSAN_LIB) -lm -ldl -lpthread

$(EMBED_TSAN_OBJDIR)/embed_limit_test: $(EMBED_TSAN_LIB) tools/embed_limit_test.c
	$(CC) $(EMBED_TSAN_CFLAGS) -Isrc -o $@ tools/embed_limit_test.c $(EMBED_TSAN_LIB) -lm -ldl -lpthread

test-embed-tsan: $(EMBED_TSAN_OBJDIR)/embed_test $(EMBED_TSAN_OBJDIR)/embed_threads_test $(EMBED_TSAN_OBJDIR)/embed_limit_test
	@echo "== ThreadSanitizer: embed_test + embed_threads_test + embed_limit_test"
	@TSAN_OPTIONS=halt_on_error=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_TSAN_OBJDIR)/embed_test > $(EMBED_TSAN_OBJDIR)/embed_test.log 2>&1; rc=$$?; tail -2 $(EMBED_TSAN_OBJDIR)/embed_test.log; exit $$rc
	@TSAN_OPTIONS=halt_on_error=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_TSAN_OBJDIR)/embed_threads_test
	@TSAN_OPTIONS=halt_on_error=1 BLOOMX_STDLIB=$(CURDIR)/stdlib $(EMBED_TSAN_OBJDIR)/embed_limit_test

embed-bench-bin: $(EMBED_LIB) tools/embed_bench.c
	$(CC) $(EMBED_CFLAGS) -Isrc -o $(EMBED_OBJDIR)/embed_bench tools/embed_bench.c $(EMBED_LIB) -lm -ldl -lpthread

bench-embed: embed-bench-bin
	@$(EMBED_OBJDIR)/embed_bench

# Individual object files (optional, for parallel builds)
$(SRCDIR)/%.o: $(SRCDIR)/%.c
	$(CC) $(CFLAGS) -c $< -o $@

debug:
	$(MAKE) CFLAGS="$(CFLAGS_DBG)" STATIC=0 all

# Convenience: make run FILE=examples/hello.bx
run: all
	@test -n "$(FILE)" || (echo "usage: make run FILE=script.bx" && exit 1)
	./$(TARGET) $(FILE)

# Run comprehensive benchmark suite
bench: all
	@echo ""
	@./$(TARGET) examples/04-bench/bench_all.bx
	@echo ""

# Smoke-test all safe examples.
# Files matching error_* and test_error* are "expected-fail" — correct behaviour
# is exit code != 0 (the interpreter must report an error without crashing).
test: all
	@PASS=0; FAIL=0; \
	for f in $$(find examples -name "*.bx" -type f); do \
	    base=$$(basename "$$f"); \
	    case "$$base" in \
	        *_bridge.bx|bench_*|gfx_*|counter*|interactive*|_stage9*|test_net_handshake*|test_net_negotiate*|test_net_file*|test_net_stdlib*|test_net_package*|test_net_close_flush*|test_net_recv_file_pending*) continue ;; \
	    esac; \
	    case "$$base" in \
	        error_*|test_error*) \
	            if ./$(TARGET) "$$f" > /dev/null 2>&1; then \
	                FAIL=$$((FAIL+1)); \
	                printf "  FAIL  $$f  (expected error exit, got success)\n"; \
	            else \
	                PASS=$$((PASS+1)); \
	                printf "  PASS  $$f  (error correctly reported)\n"; \
	            fi ;; \
	        *) \
	            if ./$(TARGET) "$$f" > /dev/null 2>&1; then \
	                PASS=$$((PASS+1)); \
	                printf "  PASS  $$f\n"; \
	            else \
	                FAIL=$$((FAIL+1)); \
	                printf "  FAIL  $$f\n"; \
	            fi ;; \
	    esac; \
	done; \
	if tools/run_net_tests.sh > /tmp/bx_nettest.log 2>&1; then \
	    PASS=$$((PASS+1)); printf "  PASS  two-process net tests\n"; \
	else \
	    FAIL=$$((FAIL+1)); printf "  FAIL  two-process net tests\n"; sed 's/^/    /' /tmp/bx_nettest.log | head -30; \
	fi; \
	if $(MAKE) --no-print-directory test-jit > /tmp/bx_jittest.log 2>&1; then \
	    PASS=$$((PASS+1)); printf "  PASS  JIT smoke tests\n"; \
	else \
	    FAIL=$$((FAIL+1)); printf "  FAIL  JIT smoke tests\n"; sed 's/^/    / ' /tmp/bx_jittest.log | head -30; \
	fi; \
	printf "\n  Results: $$PASS passed, $$FAIL failed\n"; \
	test $$FAIL -eq 0

# Regression tests for the developer CLI flags (--debug / --check / --profile).
test-cli: all
	@tools/run_cli_tests.sh

# Differential test: compare this build against a reference interpreter
# (exit status, stdout and stderr must match on every example).
# Usage: make test-diff REF=/path/to/reference-bloomx
test-diff: all
	@test -n "$(REF)" || (echo "usage: make test-diff REF=/path/to/reference-bloomx" && exit 1)
	@tools/run_differential.sh "$(REF)" ./$(TARGET)

# Slot fast-path differential: build the same sources with
# BLOOMX_SLOT_FASTPATH=0 (compile-time switch: no OP_GET_SLOT / OP_SET_SLOT is
# emitted, every reference uses the name-based opcodes; declare-before-use
# checking is unchanged) and require byte-identical behaviour on every example
# plus randomly generated programs covering scopes, loops, functions,
# closures and shadowing.  Usage: make test-slot-diff [SLOT_FUZZ_N=300]
test-slot-diff: all
	@$(CC) $(CFLAGS) -DBLOOMX_SLOT_FASTPATH=0 -o $(SLOT_NOSLOT_BIN) $(SRCS) -lm -ldl -lpthread
	@tools/run_differential.sh ./$(TARGET) $(SLOT_NOSLOT_BIN)
	@python3 tools/slot_fuzz.py ./$(TARGET) $(SLOT_NOSLOT_BIN) $(or $(SLOT_FUZZ_N),300)

# Language server (bloomx-lsp) protocol tests.
test-lsp: all
	@tools/run_lsp_tests.sh

# Run the lexer/parser libFuzzer harness under ASan/UBSan (requires clang).
# Override time with: make fuzz FUZZ_SECONDS=120
fuzz:
	@FUZZ_SECONDS=$(or $(FUZZ_SECONDS),60) tools/run_fuzz.sh $(or $(FUZZ_SECONDS),60)

# Run the scalar JSON engine libFuzzer harness under ASan/UBSan (requires clang).
# Override time with: make fuzz-json FUZZ_SECONDS=120
fuzz-json:
	@FUZZ_SECONDS=$(or $(FUZZ_SECONDS),60) tools/run_fuzz_json.sh $(or $(FUZZ_SECONDS),60)

# Run the packet-parser (net.c framing) libFuzzer harness under ASan/UBSan (needs clang).
# Override time with: make fuzz-net FUZZ_SECONDS=120
fuzz-net:
	@FUZZ_SECONDS=$(or $(FUZZ_SECONDS),60) tools/run_fuzz_net.sh $(or $(FUZZ_SECONDS),60)

# Run the same three harnesses with GCC+ASan/UBSan (no clang required).
# Override counts with: make fuzz-gcc FUZZ_GCC_ITERS=50000 FUZZ_GCC_SEED=7
fuzz-gcc:
	@tools/run_fuzz_gcc.sh $(or $(FUZZ_GCC_ITERS),20000) $(or $(FUZZ_GCC_SEED),1)

# Two-process loopback test (server + client BloomX processes over 127.0.0.1).
test-net: all
	@tools/run_net_pair.sh

# Cross-language subprocess benchmark (BloomX proc.run vs C, Python, Node, Bun).
# Override sizes with: make bench-proc ITERS=1000 CATITERS=50
bench-proc: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/procbench/run.sh $(or $(ITERS),300) $(or $(CATITERS),30)

# Subprocesses: proc.run() + stdlib/proc.bx.  Differential vs a Python
# subprocess model, catchable-error/compile-error cases, no-shell proof,
# binary output, stdin=/dev/null, wrappers and fd/zombie hygiene — run on the
# release binary and on an ASan/UBSan build (leak detection on).
PROC_ASAN_DIR ?= /tmp/bx_proc_asan
test-proc: all
	@mkdir -p $(PROC_ASAN_DIR)
	@$(CC) $(CFLAGS_DBG) -o $(PROC_ASAN_DIR)/bloomx $(SRCS) -lm -ldl -lpthread
	@python3 tools/proc_gate_test.py ./$(TARGET) $(PROC_ASAN_DIR)/bloomx

# Cross-language loopback TCP benchmark (BloomX + C, Python, Node, Go, Ruby).
# Override sizes with: make bench-net BYTES=8388608 ROUNDS=500
bench-net: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/netbench/run.sh $(or $(BYTES),33554432) $(or $(ROUNDS),2000)

# Cross-language FFI benchmark: calling C libm cos() through each language's
# own bridge (BloomX FFI, C direct, Python ctypes, Bun bun:ffi).
# Override with: make bench-ffi ITER=1000000 REPS=5
bench-ffi: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/ffibench/run.sh $(or $(ITER),2000000) $(or $(REPS),3)

# Gate 2 FFI benchmark + visual report: str/none returns, ffi.errno(), edge
# numbers and native JIT reference loops vs C, plus the full stress benchmark.
# Writes docs/archive/ffi/GATE2_BENCH_REPORT.html and docs/archive/ffi/gate2_bench_results.json.
# Override with: make bench-gate2 G2_N=200000 REPS=3 SKIP_STRESS=1
bench-gate2: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/gate2bench/run.sh

# Gate 3a-2/3b/3c FFI benchmark + visual report: in-pointers, structs and
# callbacks vs C direct and Python ctypes. Writes
# docs/archive/ffi/FFI_GATE3_BENCH_REPORT.html and docs/archive/ffi/ffi_gate3_bench_results.json.
# Override with: make bench-ffi3 BENCH_N=200000 REPS=5
bench-ffi3: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/ffi3bench/run.sh

# Gate 3a handle-argument JIT benchmark: a native-compiled function loop calling
# a foreign function with a `handle` argument, next to the same loop calling an
# i32 foreign function and a no-call baseline loop.  Override with:
# make bench-jit-handle BENCH_N=5000000 REPS=5
bench-jit-handle: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) tools/jithandlebench/run.sh $(or $(BENCH_N),5000000) $(or $(REPS),5)

# Graphics shim benchmark: BloomX FFI vs C direct vs Python ctypes over
# shim/libbxgfx.so (SDL dummy driver, deterministic).  Needs the shim built.
bench-gfx: all shim
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) bash tools/gfxbench/run.sh $(or $(REPS),3)

bench-gfx-aurora: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) bash tools/gfxbench/run_aurora.sh $(or $(REPS),3)

# Every benchmark suite in one pass: core, cross-language 16-program suite,
# JIT kernels, funcbench, jit loops/diverse, bxcache, FFI (cos/gate2/gfx), net.
# Override with: make bench-all SUITES="ffi gate2 gfx"
bench-all: all
	@BLOOMX_BIN=$(CURDIR)/$(TARGET) bash tools/bench_all.sh $(SUITES)

# Native JIT tests: Phase 1 layer tests (W^X code buffer, emitter, labels) and
# the "normal math" differential test (native code vs bytecode VM).
JIT_CORE_SRCS = $(SRCDIR)/jit/jit_mem.c $(SRCDIR)/jit/jit_x64.c
JIT_TEST_SRCS  = $(JIT_CORE_SRCS) $(SRCDIR)/jit/jit_site.c $(SRCDIR)/jit/jit_diag.c $(SRCDIR)/jit/jit_math.c $(SRCDIR)/jit/jit_callgraph.c $(SRCDIR)/jit/jit_runner.c $(SRCDIR)/jit/jit_loop_runner.c $(SRCDIR)/jit/jit_func_runner.c $(SRCDIR)/vm.c $(SRCDIR)/error.c \
                 $(SRCDIR)/lexer.c $(SRCDIR)/parser.c $(SRCDIR)/value.c $(SRCDIR)/env.c \
                 $(SRCDIR)/json.c $(SRCDIR)/net.c $(SRCDIR)/proc.c $(SRCDIR)/help.c $(SRCDIR)/repl_history.c $(SRCDIR)/bxcache.c $(SRCDIR)/ffi.c $(SRCDIR)/tls_cleanup.c $(SRCDIR)/embed.c $(SRCDIR)/limit.c $(SJIT_SRCS)
test-jit: $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_math.h tools/jit_smoke.c tools/jit_math_test.c
	@$(CC) $(CFLAGS) -o jit_smoke tools/jit_smoke.c $(JIT_CORE_SRCS)
	@./jit_smoke
	@$(CC) $(CFLAGS) -Isrc -o jit_math_test tools/jit_math_test.c $(JIT_TEST_SRCS) -lm -ldl -lpthread
	@./jit_math_test

# JIT vs VM vs C benchmark (timings are machine-dependent).
bench-jit: $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_math.h $(SRCDIR)/jit/jit_runner.h tools/jit_bench.c
	@$(CC) $(CFLAGS) -Isrc -o jit_bench tools/jit_bench.c $(JIT_TEST_SRCS) -lm -ldl -lpthread
	@./jit_bench

# Differential fuzzer: random math/comparison expressions, native JIT vs the
# pure bytecode VM (both direct and through the compiler fast path).
# Override the run: make fuzz-jit FUZZ_ARGS="50000 12345"
fuzz-jit: $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_math.h $(SRCDIR)/jit/jit_runner.h tools/jit_fuzz.c
	@$(CC) $(CFLAGS) -Isrc -o jit_fuzz tools/jit_fuzz.c $(JIT_TEST_SRCS) -lm -ldl -lpthread
	@./jit_fuzz $(FUZZ_ARGS)

# Differential fuzzer for B2 whole-loop JIT: random `cycle while` programs,
# fast-path build vs pure bytecode VM (values, error text, error line, exit
# codes).  Default 3000 seeds; override with LOOP_FUZZ_ARGS="5000 424242".
# Also builds a VM-only binary and compares CLI output/exit status on a set
# of generated programs.
LOOP_VMONLY_BIN ?= /tmp/bx_loop_fuzz_vmonly
# Item 9c (M1): the same fuzzer also generates leaf function-body programs
# and recursion-depth probes; tools/func_depth_cli.py compares them through
# the real binaries (fast vs -DBLOOMX_JIT_FASTPATH=0), including the VM's
# `call stack overflow` boundary at 4094/4095 levels.
FUNC_CLI_N ?= 80
fuzz-loop-jit: $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_math.h $(SRCDIR)/jit/jit_runner.h $(SRCDIR)/jit/jit_loop_runner.h $(SRCDIR)/jit/jit_func_runner.h tools/jit_loop_fuzz.c
	@$(CC) $(CFLAGS) -Isrc -o jit_loop_fuzz tools/jit_loop_fuzz.c $(JIT_TEST_SRCS) -lm -ldl -lpthread
	@./jit_loop_fuzz $(or $(LOOP_FUZZ_ARGS),3000 1)
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(LOOP_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/loop_fuzz_cli.py ./jit_loop_fuzz ./$(TARGET) $(LOOP_VMONLY_BIN) $(or $(LOOP_CLI_N),250)
	@python3 tools/func_depth_cli.py ./jit_loop_fuzz ./$(TARGET) $(LOOP_VMONLY_BIN) $(or $(FUNC_CLI_N),80)

# Constant pool differential: dedupe + the wide OP_CONST16 / OP_CLOSURE16
# overflow path.  Generates programs with >256 literal occurrences and >256
# distinct literals per chunk and compares the normal binary against a
# -DBLOOMX_JIT_FASTPATH=0 (VM-only) build byte-for-byte.  Override the run:
# make test-const-diff CONST_FUZZ_N=200
CONST_VMONLY_BIN ?= /tmp/bx_const_vmonly

# REPL history: unit tests for the custom slot-pool + hash-index store, and a
# pseudo-terminal test of up/down-arrow history and persistence.
test-repl-history: all
	@$(CC) $(CFLAGS) -Isrc -o /tmp/repl_history_test tools/repl_history_test.c $(SRCDIR)/repl_history.c
	@/tmp/repl_history_test
	@python3 tools/repl_history_pty_test.py ./$(TARGET)
# Compiled-program cache (.bxc): unit tests for the AST serializer/validator
# (round trip, bytecode identity, corrupt-payload safety) and CLI tests for
# hit/miss, invalidation, error parity, imports and the default cache dir.
test-bxcache: all
	@$(CC) $(CFLAGS) -fno-lto -Isrc -o /tmp/bxcache_test tools/bxcache_test.c $(filter-out $(SRCDIR)/main.c,$(SRCS)) -lm -ldl -lpthread
	@/tmp/bxcache_test
	@python3 tools/bxcache_test.py ./$(TARGET)
test-const-diff: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(CONST_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/const_fuzz.py ./$(TARGET) $(CONST_VMONLY_BIN) $(or $(CONST_FUZZ_N),120)

# SJIT Stage 0: marker plumbing always declines to the VM; outputs identical.
SJIT_VMONLY_BIN ?= /tmp/bx_sjit_vmonly
test-sjit-stage0: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@sh tools/sjit_stage0_check.sh ./$(TARGET) $(SJIT_VMONLY_BIN)

# SJIT Stage 1: string functions run natively.  Differential vs VM-only,
# valid corpus, fault corpus, deopt/guard counters and a random fuzzer.
SJIT_VALID_N ?= 100
SJIT_FUZZ_N  ?= 120
test-sjit-stage1: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_diff.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_valid_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_VALID_N) 1
	@python3 tools/sjit_fault_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_deopt_stress.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_FUZZ_N) 1

# SJIT Stage 3: list functions run natively.  Full gate line: differential,
# valid/fault/deopt corpora, COW-aliasing corpus (own line), metamorphic
# list tests, list fuzzer (N=200) and the Stage 1 string fuzzer.
SJIT_LIST_FUZZ_N ?= 200
SJIT_MAP_FUZZ_N ?= 200
test-sjit-stage3: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_diff.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_valid_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_VALID_N) 1
	@python3 tools/sjit_fault_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_deopt_stress.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_cow_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LIST_FUZZ_N) 1
	@python3 tools/sjit_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_FUZZ_N) 1

test-sjit-stage4: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_diff.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_valid_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_VALID_N) 1
	@python3 tools/sjit_fault_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_deopt_stress.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_cow_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LIST_FUZZ_N) 1
	@python3 tools/sjit_map_cow_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_map_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_map_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_MAP_FUZZ_N) 1
	@python3 tools/sjit_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_FUZZ_N) 1

# SJIT Stage 5a: direct calls to known pure leaf functions are inlined;
# every callee binding is recorded in the spec and re-validated on every
# native entry (rebinding deopts the whole caller to the VM).  Full gate
# line: every Stage 4 suite plus the Stage 5a call corpus, metamorphic tests
# and the call fuzzer.
SJIT_CALL_FUZZ_N ?= 200
test-sjit-stage5: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_diff.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_valid_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_VALID_N) 1
	@python3 tools/sjit_fault_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_deopt_stress.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_cow_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_list_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LIST_FUZZ_N) 1
	@python3 tools/sjit_map_cow_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_map_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_map_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_MAP_FUZZ_N) 1
	@python3 tools/sjit_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_FUZZ_N) 1
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_CALL_FUZZ_N) 1

# SJIT Stage 5b: calls through function-valued parameters (inline-cached
# callee identity) and `letx` local function aliases.  Focused gate: the call
# corpus (5a + 5b scenarios), metamorphic cases, the call fuzzer on two seeds,
# and the 3-way torture example parity check.
SJIT_CALL5B_FUZZ_N ?= 300
test-sjit-stage5b: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_CALL_FUZZ_N) 1
	@python3 tools/sjit_call_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_CALL5B_FUZZ_N) 7
	@T=examples/05-torture/test_sjit_calls.bx; \
	 $(SJIT_VMONLY_BIN) $$T > $(SJIT_VMONLY_BIN).tvm.out 2> $(SJIT_VMONLY_BIN).tvm.err; a=$$?; \
	 BLOOMX_SJIT=0 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tjit.out 2> $(SJIT_VMONLY_BIN).tjit.err; b=$$?; \
	 BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tsj.out 2> $(SJIT_VMONLY_BIN).tsj.err; c=$$?; \
	 sed '/^sjit: /d' $(SJIT_VMONLY_BIN).tsj.err > $(SJIT_VMONLY_BIN).tsj.err2; \
	 test $$a -eq 0 && test $$a -eq $$b && test $$a -eq $$c && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tjit.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tsj.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tjit.err && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tsj.err2 && \
	 echo "sjit_torture_calls: 3-way byte-identical (rc=0) $$(grep '^sjit:' $(SJIT_VMONLY_BIN).tsj.err)"

# SJIT Stage 5c: closures and captured variables (reads/writes through the
# function's closure environment, including captures used by inlined callees).
# Focused gate: the full call corpus (5a + 5b + 5c), metamorphic cases, the
# call fuzzer on two seeds (closure shapes included), and the 3-way torture
# example parity check.
SJIT_CALL5C_FUZZ_N ?= 300
test-sjit-stage5c: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_meta.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_call_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_CALL_FUZZ_N) 1
	@python3 tools/sjit_call_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_CALL5C_FUZZ_N) 13
	@T=examples/05-torture/test_sjit_calls.bx; \
	 $(SJIT_VMONLY_BIN) $$T > $(SJIT_VMONLY_BIN).tvm.out 2> $(SJIT_VMONLY_BIN).tvm.err; a=$$?; \
	 BLOOMX_SJIT=0 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tjit.out 2> $(SJIT_VMONLY_BIN).tjit.err; b=$$?; \
	 BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tsj.out 2> $(SJIT_VMONLY_BIN).tsj.err; c=$$?; \
	 sed '/^sjit: /d' $(SJIT_VMONLY_BIN).tsj.err > $(SJIT_VMONLY_BIN).tsj.err2; \
	 test $$a -eq 0 && test $$a -eq $$b && test $$a -eq $$c && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tjit.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tsj.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tjit.err && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tsj.err2 && \
	 echo "sjit_torture_calls: 3-way byte-identical (rc=0) $$(grep '^sjit:' $(SJIT_VMONLY_BIN).tsj.err)"

# SJIT Stage 6b: whole-loop native sites (top-level `cycle while` loops the
# JIT declines) + Stage 6c top-level `if/elif/else` block sites.  Focused
# gate: loop + block corpora, loop/block differential fuzzers on several
# seeds, and 3-way torture example parity.
SJIT_LOOP6B_FUZZ_N ?= 150
SJIT_BLOCK6C_FUZZ_N ?= 120
SJIT_LOOP_P3_FUZZ_N ?= 80
SJIT_LOOP_P4_FUZZ_N ?= 80
SJIT_LOOP_P5_FUZZ_N ?= 80
test-sjit-stage6b: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 1
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 13

test-sjit-stage6c: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 1
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 13
	@python3 tools/sjit_block_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 1
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 13
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 101
	@T=examples/05-torture/test_sjit_calls.bx; \
	 $(SJIT_VMONLY_BIN) $$T > $(SJIT_VMONLY_BIN).tvm.out 2> $(SJIT_VMONLY_BIN).tvm.err; a=$$?; \
	 BLOOMX_SJIT=0 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tjit.out 2> $(SJIT_VMONLY_BIN).tjit.err; b=$$?; \
	 BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tsj.out 2> $(SJIT_VMONLY_BIN).tsj.err; c=$$?; \
	 sed '/^sjit: /d' $(SJIT_VMONLY_BIN).tsj.err > $(SJIT_VMONLY_BIN).tsj.err2; \
	 test $$a -eq 0 && test $$a -eq $$b && test $$a -eq $$c && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tjit.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tsj.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tjit.err && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tsj.err2 && \
	 echo "sjit_torture_calls: 3-way byte-identical (rc=0) $$(grep '^sjit:' $(SJIT_VMONLY_BIN).tsj.err)"

# SJIT Stage 6d: loops whose string binding concatenates its own previous
# value (`s = s + R` etc.) decline to the VM's OP_APPEND path instead of
# running native concat.  Gate: full call corpus (incl. the new decline and
# control scenarios), loop/block corpora and fuzzers on the usual seeds, and
# 3-way torture parity.
# Polish 1: JIT runtime loop/block fallback chains into the SJIT site that
# follows the JIT op before ordinary bytecode.  The stage6d gate (corpus, loop
# and block fuzzers, torture 3-way) already covers the new corpus scenarios.
# Polish 2: `and`/`or` short-circuit in JIT and SJIT.  The same gate covers
# the new `logic_*` and `block_logic_*` corpus scenarios plus the JIT math
# and CLI checks (`make test-jit`, `tools/run_cli_tests.sh`).
# Polish 3: `cycle N` (hidden counter) and `cycle each` (typed list / string
# iteration, snapshot, two-var index/value) SJIT loop sites.  The same gate
# covers the new `p3_*` corpus scenarios; the alias adds the P3 fuzzer.
test-sjit-polish3: test-sjit-polish2
	@python3 tools/sjit_loop_p3_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P3_FUZZ_N) 1
	@python3 tools/sjit_loop_p3_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P3_FUZZ_N) 37

# Polish 4: `* / %` and float/mixed arithmetic with VM-exact overflow and
# division-by-zero behaviour, empty-map accumulator loops (subset key guard),
# and `letx` locals inside if/else branches in native loops.  The alias adds
# the P4 arithmetic/error fuzzer; the corpus carries one scenario per finding.
test-sjit-polish4: test-sjit-polish3
	@python3 tools/sjit_arith_p4_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P4_FUZZ_N) 1
	@python3 tools/sjit_arith_p4_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P4_FUZZ_N) 53

# Polish 5: selective builtins `str.replace` and `list.slice` in native loop,
# function and block sites, with VM-exact error parity when types decline.
test-sjit-polish5: test-sjit-polish4
	@python3 tools/sjit_builtins_p5_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P5_FUZZ_N) 1
	@python3 tools/sjit_builtins_p5_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP_P5_FUZZ_N) 71

test-sjit-polish2: test-sjit-polish1

test-sjit-polish1: test-sjit-stage6d

test-sjit-stage6d: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(SJIT_VMONLY_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/sjit_call_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 1
	@python3 tools/sjit_loop_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_LOOP6B_FUZZ_N) 13
	@python3 tools/sjit_block_corpus.py ./$(TARGET) $(SJIT_VMONLY_BIN)
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 1
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 13
	@python3 tools/sjit_block_fuzz.py ./$(TARGET) $(SJIT_VMONLY_BIN) $(SJIT_BLOCK6C_FUZZ_N) 101
	@T=examples/05-torture/test_sjit_calls.bx; \
	 $(SJIT_VMONLY_BIN) $$T > $(SJIT_VMONLY_BIN).tvm.out 2> $(SJIT_VMONLY_BIN).tvm.err; a=$$?; \
	 BLOOMX_SJIT=0 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tjit.out 2> $(SJIT_VMONLY_BIN).tjit.err; b=$$?; \
	 BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 ./$(TARGET) $$T > $(SJIT_VMONLY_BIN).tsj.out 2> $(SJIT_VMONLY_BIN).tsj.err; c=$$?; \
	 sed '/^sjit: /d' $(SJIT_VMONLY_BIN).tsj.err > $(SJIT_VMONLY_BIN).tsj.err2; \
	 test $$a -eq 0 && test $$a -eq $$b && test $$a -eq $$c && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tjit.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.out $(SJIT_VMONLY_BIN).tsj.out && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tjit.err && \
	 cmp -s $(SJIT_VMONLY_BIN).tvm.err $(SJIT_VMONLY_BIN).tsj.err2 && \
	 echo "sjit_torture_calls: 3-way byte-identical (rc=0) $$(grep '^sjit:' $(SJIT_VMONLY_BIN).tsj.err)"

clean:
	rm -f $(TARGET) $(LSP_TARGET) jit_smoke jit_math_test jit_bench jit_fuzz jit_loop_fuzz
	rm -f $(SRCDIR)/*.o

help:
	@echo "  make           — release build  (-O3 -flto)"
	@echo "  make debug     — debug build    (-O0 -g -fsanitize=address,undefined)"
	@echo "  make bench     — run benchmark suite"
	@echo "  make bench-gate2 — Gate 2 FFI benchmark + docs/archive/ffi/GATE2_BENCH_REPORT.html"
	@echo "  make bench-gfx  — graphics shim benchmark (BloomX FFI vs C vs ctypes)"
	@echo "  make bench-gfx-aurora — AURORA sky+water benchmark (BloomX/C/Python/Bun)"
	@echo "  make bench-all  — every benchmark suite (SUITES=\"...\" to subset)"
	@echo "  make test      — smoke-test all examples (error demos counted as pass)"
	@echo "  make test-cli  — CLI flag tests (--debug / --check / --profile)"
	@echo "  make test-proc — proc.run() + stdlib/proc.bx gate (incl. ASan/UBSan)"
	@echo "  make test-embed — embedding experiment: libbloomx.a + C host test"
	@echo "  make bench-embed — embedding boundary micro-benchmark (call/get/set)"
	@echo "  make bench-proc — subprocess benchmark: proc.run vs C/Python/Node/Bun"
	@echo "  make test-diff REF=bin — differential test against a reference binary"
	@echo "  make test-lsp  — language server (bloomx-lsp) protocol tests"
	@echo "  make test-jit  — native JIT layer tests (W^X buffer, emitter, labels)"
	@echo "  make fuzz      — libFuzzer lexer/parser under ASan/UBSan (needs clang)"
	@echo "  make shim      — build shim/libbxgfx.so (SDL2 dev files needed)"
	@echo "  make test-ffi-gate3bc — in-pointers, structs, callbacks (incl. ASan/UBSan)"
	@echo "  make test-ffi-stage4 — header mini-parser, JitSite FfiFunc regression, report pin"
	@echo "  make test-ffi-gfx — SDL2 graphics shim tests (incl. ASan/UBSan)"
	@echo "  make run FILE=script.bx"
	@echo "  make clean"

# FFI Stage 1 (libm proof of concept): loader, marshalling, error handling.
test-ffi-stage1: all
	@python3 tools/ffi_stage1_test.py ./$(TARGET)

# Native JIT FFI: foreign calls emitted as direct SysV calls in loops and
# function bodies.  Also builds a -DBLOOMX_JIT_FLOAT=0 binary to check that
# float foreign calls decline to the VM while integer ones stay native.
JIT_FFI_NOFLOAT_BIN ?= /tmp/bx_jit_ffi_nofloat
JIT_FFI_VM_BIN ?= /tmp/bx_jit_ffi_vm
test-jit-ffi: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FLOAT=0 -o $(JIT_FFI_NOFLOAT_BIN) $(SRCS) -lm -ldl -lpthread
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(JIT_FFI_VM_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/jit_ffi_test.py ./$(TARGET) $(JIT_FFI_NOFLOAT_BIN) $(JIT_FFI_VM_BIN)

# FFI Gate 3a: out-parameters, opaque handles, consumes (VM oracle; JIT/SJIT
# decline pointer/handle sites).  Also builds a VM-only reference binary.
GATE3A_VM_BIN ?= /tmp/bx_gate3a_vm
test-ffi-gate3a: all
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(GATE3A_VM_BIN) $(SRCS) -lm -ldl -lpthread
	@python3 tools/ffi_gate3a_test.py ./$(TARGET) $(GATE3A_VM_BIN)

# FFI Gate 3a-2/3b/3c: in-pointers, structs (by-value/in/out) and callbacks.
# Includes an ASan/UBSan leak-checked lane.  All three gates are VM-only.
GATE3BC_ASAN_DIR ?= /tmp/bx_gate3bc_asan
test-ffi-gate3bc: all
	@mkdir -p $(GATE3BC_ASAN_DIR)
	@$(CC) $(CFLAGS_DBG) -DBLOOMX_JIT_FASTPATH=0 -o $(GATE3BC_ASAN_DIR)/bloomx $(SRCS) -lm -ldl -lpthread
	@python3 tools/ffi_gate3bc_test.py ./$(TARGET) $(GATE3BC_ASAN_DIR)/bloomx

# FFI Stage 4.1 + 4.4: header mini-parser tool and the JitSite FfiFunc
# retain/release regression (incl. ASan/UBSan lane).
test-ffi-stage4: all
	@mkdir -p $(GATE3BC_ASAN_DIR)
	@$(CC) $(CFLAGS_DBG) -DBLOOMX_JIT_FASTPATH=0 -o $(GATE3BC_ASAN_DIR)/bloomx $(SRCS) -lm -ldl -lpthread
	@python3 tools/ffi_header_test.py ./$(TARGET)
	@python3 tools/ffi_jitsite_test.py ./$(TARGET) $(GATE3BC_ASAN_DIR)/bloomx

# SDL2 graphics shim: shim/libbxgfx.so, a flat C library over the Gate 3a FFI.
# Not part of `all` — needs SDL2 development files and is shipped per platform.
shim:
	@$(MAKE) --no-print-directory -C shim all

# Graphics shim tests: standalone C selftest (API + event flattening) plus the
# BloomX end-to-end suite, including an ASan/UBSan leak-checked lane with an
# instrumented shim and VM-only interpreter reference build.
GFX_VM_BIN ?= /tmp/bx_gfx_vm
GFX_ASAN_DIR ?= /tmp/bx_gfx_asan
test-ffi-gfx: all
	@$(MAKE) --no-print-directory -C shim all selftest
	@SDL_VIDEODRIVER=dummy ./shim/bxgfx_selftest
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(GFX_VM_BIN) $(SRCS) -lm -ldl -lpthread
	@mkdir -p $(GFX_ASAN_DIR)
	@$(CC) $(CFLAGS_DBG) -fPIC -shared $$(pkg-config --cflags sdl2) -o $(GFX_ASAN_DIR)/libbxgfx.so shim/bxgfx.c $$(pkg-config --libs sdl2)
	@$(CC) $(CFLAGS_DBG) -DBLOOMX_JIT_FASTPATH=0 -o $(GFX_ASAN_DIR)/bloomx $(SRCS) -lm -ldl -lpthread
	@python3 tools/bxgfx_test.py ./$(TARGET) $(GFX_VM_BIN) $(GFX_ASAN_DIR)/bloomx shim/libbxgfx.so $(GFX_ASAN_DIR)/libbxgfx.so

# Deterministic FFI fuzzer: random valid/invalid calls over one C fixture,
# compared against a Python model on default, VM-only and ASan/UBSan lanes.
test-ffi-fuzz: all
	@mkdir -p $(GFX_ASAN_DIR)
	@$(CC) $(CFLAGS) -DBLOOMX_JIT_FASTPATH=0 -o $(GFX_VM_BIN) $(SRCS) -lm -ldl -lpthread
	@$(CC) $(CFLAGS_DBG) -DBLOOMX_JIT_FASTPATH=0 -o $(GFX_ASAN_DIR)/bloomx $(SRCS) -lm -ldl -lpthread
	@python3 tools/ffi_fuzz.py ./$(TARGET) $(GFX_VM_BIN) $(GFX_ASAN_DIR)/bloomx
