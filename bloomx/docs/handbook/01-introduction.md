# 1. What is BloomX

BloomX is a statically-compiled, dynamically-typed scripting language built from scratch in C. Its primary goal is to run complex, heavy workloads on old and resource-constrained hardware — fast, efficiently, and without crashing under load.

It is not trying to be Python. It is not trying to be Lua. It has its own syntax, its own philosophy, and its own way of doing things. Every design decision — from the `<|`/`|>` comparison operators to the `<~` return arrow — exists to keep the language unambiguous, readable at a glance, and free of the parser headaches that come with angle brackets or semicolons.

BloomX compiles source code to bytecode at runtime and executes it on a purpose-built stack-based virtual machine. The entire implementation — lexer, parser, compiler, VM, standard library — lives in a single small binary that starts instantly and stays out of the way.

---

**Next:** [Architecture](02-architecture.md)
