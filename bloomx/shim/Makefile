# bxgfx — flat SDL2 graphics shim for BloomX's Gate 3a FFI.
# Needs SDL2 development files (pkg-config sdl2).  Build outputs are
# libbxgfx.so (dlopen'd by BloomX as `foreign "shim/libbxgfx.so"` from the
# project root) and the standalone selftest driver.

CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
          -Wno-unused-parameter -Wno-sign-compare
ASAN_FLAGS = -O1 -g -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L \
             -Wno-unused-parameter -Wno-sign-compare -fsanitize=address,undefined
SDL_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL_LIBS   := $(shell pkg-config --libs sdl2 2>/dev/null)

.PHONY: all selftest asan asan-selftest clean

all: libbxgfx.so

libbxgfx.so: bxgfx.c bxgfx.h
	@test -n "$(SDL_LIBS)" || (echo "bxgfx: SDL2 development files not found (install libsdl2-dev)" >&2; exit 1)
	$(CC) $(CFLAGS) -fPIC -shared $(SDL_CFLAGS) -o $@ bxgfx.c $(SDL_LIBS)

bxgfx_selftest: bxgfx_selftest.c bxgfx.c bxgfx.h
	@test -n "$(SDL_LIBS)" || (echo "bxgfx: SDL2 development files not found (install libsdl2-dev)" >&2; exit 1)
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ bxgfx_selftest.c bxgfx.c $(SDL_LIBS)

selftest: bxgfx_selftest

# ASan/UBSan builds for the leak-free gate.
libbxgfx_asan.so: bxgfx.c bxgfx.h
	@test -n "$(SDL_LIBS)" || (echo "bxgfx: SDL2 development files not found (install libsdl2-dev)" >&2; exit 1)
	$(CC) $(ASAN_FLAGS) -fPIC -shared $(SDL_CFLAGS) -o $@ bxgfx.c $(SDL_LIBS)

bxgfx_selftest_asan: bxgfx_selftest.c bxgfx.c bxgfx.h
	@test -n "$(SDL_LIBS)" || (echo "bxgfx: SDL2 development files not found (install libsdl2-dev)" >&2; exit 1)
	$(CC) $(ASAN_FLAGS) $(SDL_CFLAGS) -o $@ bxgfx_selftest.c bxgfx.c $(SDL_LIBS)

asan: libbxgfx_asan.so

asan-selftest: bxgfx_selftest_asan
	SDL_VIDEODRIVER=dummy ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./bxgfx_selftest_asan

clean:
	rm -f libbxgfx.so bxgfx_selftest libbxgfx_asan.so bxgfx_selftest_asan
