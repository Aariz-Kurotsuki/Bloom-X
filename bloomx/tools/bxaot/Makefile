# bxaot — Bloom-X ahead-of-time compiler (typed subset -> x86-64 ELF)
CC      ?= cc
CFLAGS  ?= -O2 -g -std=c99 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
LDFLAGS ?=

SRC = src/main.c src/util.c src/lexer.c src/parser.c src/typecheck.c src/codegen.c
OBJ = $(SRC:.c=.o)
BIN = bxaot

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

src/%.o: src/%.c src/bxaot.h
	$(CC) $(CFLAGS) -c -o $@ $<

test: $(BIN)
	./tests/run_tests.sh

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="-O1 -g -std=c99 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer" test

clean:
	rm -f $(OBJ) $(BIN)

.PHONY: all test sanitize clean
