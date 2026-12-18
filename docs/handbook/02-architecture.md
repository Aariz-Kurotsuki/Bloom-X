# 2. Architecture

Understanding how BloomX works internally makes everything else click. Source code passes through four stages before anything executes.

```
Source (.bx file)
      │
      ▼
  [ Lexer ]          lexer.c
  Converts raw text to a flat stream of tokens.
  Tracks line/column for precise error reporting.
      │
      ▼
  [ Parser ]         parser.c
  Consumes tokens and builds an Abstract Syntax Tree (AST).
  Handles precedence, block structure, and all language constructs.
      │
      ▼
  [ Compiler ]       vm.c (compile_node)
  Walks the AST and emits bytecode instructions into a Chunk.
  Performs constant folding, name pool deduplication, and
  resolves all builtin dispatch at compile time — not runtime.
      │
      ▼
  [ Virtual Machine ]  vm.c (vm_run)
  Executes bytecode on a stack-based VM.
  Manages a scope chain of hash-table environments (Env).
  Handles I/O, error recovery, and stdlib calls.
```

## Key Data Structures

**BloomValue** (`value.h`) — a tagged union representing any value in the language. Every variable, argument, return value, and stack slot is a `BloomValue`. The tag field identifies the type; the union holds the actual data. Strings are heap-allocated and reference-counted. Lists store values in a flat contiguous array for cache locality.

**Chunk** — a compiled function or script body. Contains the bytecode array, a constant pool (for literal values and name strings), and line number information for error reporting.

**Env** (`env.c`) — a variable scope implemented as an open-addressing hash table. Each function call or block creates a child Env that chains to its parent. Variable lookup walks up the chain. Because it's a hash table, lookup is O(1) average — critical for tight loops.

**VM** (`vm.h`) — the execution engine. Holds the instruction pointer, a value stack, the current Env chain, a try-frame stack for error recovery, and metadata like script arguments.

**Error system** (`error.c`) — all errors go through a single path. The error function fills a message buffer, prints a Rust-style source snippet with a caret indicator, and calls `longjmp` to unwind to either the nearest try-frame or the top-level `setjmp` in `main.c`. No exceptions, no heap allocation on the error path.

---

**Prev:** [Introduction](01-introduction.md) | **Next:** [Quick Start](03-quick-start.md)
