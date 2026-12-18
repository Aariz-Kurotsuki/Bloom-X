# ─── BloomX Makefile ─────────────────────────────────────────────────────────

CC      = gcc
TARGET  = bloomx
LSP_TARGET = bloomx-lsp
SRCDIR  = src
JIT_SRCS = $(SRCDIR)/jit/jit_mem.c $(SRCDIR)/jit/jit_x64.c $(SRCDIR)/jit/jit_site.c $(SRCDIR)/jit/jit_diag.c $(SRCDIR)/jit/jit_math.c $(SRCDIR)/jit/jit_runner.c $(SRCDIR)/jit/jit_loop_runner.c
SRCS    = $(SRCDIR)/main.c $(SRCDIR)/error.c $(SRCDIR)/lexer.c $(SRCDIR)/parser.c $(SRCDIR)/value.c $(SRCDIR)/env.c $(SRCDIR)/json.c $(SRCDIR)/net.c $(SRCDIR)/vm.c $(SRCDIR)/help.c $(JIT_SRCS)
# Language server: the front end + VM sources without main.c, plus lsp.c.
LSP_SRCS = $(filter-out $(SRCDIR)/main.c,$(SRCS)) $(SRCDIR)/lsp.c
HDRS    = $(SRCDIR)/error.h $(SRCDIR)/lexer.h $(SRCDIR)/parser.h $(SRCDIR)/value.h $(SRCDIR)/env.h $(SRCDIR)/json.h $(SRCDIR)/json_backend.h $(SRCDIR)/net.h $(SRCDIR)/vm.h $(SRCDIR)/help.h $(SRCDIR)/jit/jit.h $(SRCDIR)/jit/jit_site.h $(SRCDIR)/jit/jit_diag.h $(SRCDIR)/jit/jit_math.h $(SRCDIR)/jit/jit_runner.h $(SRCDIR)/jit/jit_loop_runner.h

# Release: full optimisation + link-time optimisation
CFLAGS_REL = -O3 -flto -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
             -Wno-unused-parameter -Wno-sign-compare

# Debug: no optimisation, address sanitiser, debug symbols
CFLAGS_DBG = -O0 -g -DDEBUG -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
             -fsanitize=address,undefined

CFLAGS ?= $(CFLAGS_REL)

# ─── Targets ──────────────────────────────────────────────────────────────────

.PHONY: all debug run bench test clean help

all: $(TARGET) $(LSP_TARGET)

$(TARGET): $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(SRCS) -lm

$(LSP_TARGET): $(LSP_SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(LSP_SRCS) -lm

debug:
	$(MAKE) CFLAGS="$(CFLAGS_DBG)" all

# Convenience: make run FILE=examples/01-basic/hello.bx
run: all
	@test -n "$(FILE)" || (echo "usage: make run FILE=script.bx" && exit 1)
	./$(TARGET) $(FILE)

# Run the benchmark suite
bench: all
	@echo ""
	@./$(TARGET) examples/04-bench/bench_all.bx
	@echo ""

# Smoke-test all examples.
# Files matching error_* and test_error* are "expected-fail" — correct behaviour
# is exit code != 0 (the interpreter must report an error without crashing).
test: all
	@PASS=0; FAIL=0; \
	for f in $$(find examples -name "*.bx" -type f); do \
	    base=$$(basename "$$f"); \
	    case "$$base" in \
	        bench_*|counter*|interactive*|_stage9*|test_net_handshake*|test_net_negotiate*|test_net_file*|test_net_stdlib*|test_net_package*|test_net_close_flush*|test_net_recv_file_pending*) continue ;; \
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
	printf "\n  Results: $$PASS passed, $$FAIL failed\n"; \
	test $$FAIL -eq 0

clean:
	rm -f $(TARGET) $(LSP_TARGET)
	rm -f $(SRCDIR)/*.o

help:
	@echo "  make           — release build  (-O3 -flto)"
	@echo "  make debug     — debug build    (-O0 -g -fsanitize=address,undefined)"
	@echo "  make bench     — run benchmark suite"
	@echo "  make test      — smoke-test all examples (error demos counted as pass)"
	@echo "  make run FILE=script.bx"
	@echo "  make clean"
