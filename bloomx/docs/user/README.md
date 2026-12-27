# BloomX — User Documentation

This folder is for people **writing BloomX programs**. Everything about the
language, standard library, and runtime behaviour as seen from a script lives
here or is linked from here. Embedding BloomX in a C program is covered in the
[embedding guide](../EMBEDDING.md). Internals (VM, JIT, SJIT, hardening history)
are documented separately and are not part of this release package.

## Start here

| Document | What it covers |
|---|---|
| [Project README](../../README.md) | Build, run a script, REPL, CLI flags, examples |
| [Introduction](01-introduction.md) | What BloomX is and why it exists |
| [Syntax quick sheet](02-syntax.md) | Every statement, operator, literal and keyword on one page |
| [Language Reference](../../LANGUAGE.md) | Types, variables, operators, strings, lists, maps, control flow, functions, errors, built-ins, stdlib, modules, runtime limits, REPL |
| [Complete guide](../bloomx_docs.md) | The long-form user guide: quick start, syntax rules, standard library, performance guide, FFI usage |

## By topic

- **Build and run** — [Project README](../../README.md#build) and [Running Tests](../../../CONTRIBUTING.md#running-tests)
- **Basics and syntax** — [Introduction](01-introduction.md), [Syntax quick sheet](02-syntax.md), [Complete guide §3–§4](../bloomx_docs.md)
- **Types, variables, operators** — [Language Reference](../../LANGUAGE.md), [Complete guide §5–§7](../bloomx_docs.md)
- **Strings, lists, maps** — [Complete guide §8–§10](../bloomx_docs.md), [Language Reference](../../LANGUAGE.md)
- **Control flow, functions, errors** — [Complete guide §11–§13](../bloomx_docs.md), [Language Reference](../../LANGUAGE.md)
- **Built-ins and standard library** — [Complete guide §14–§15](../bloomx_docs.md), `../../stdlib/`
- **Modules** — [Complete guide §16](../bloomx_docs.md), [Language Reference](../../LANGUAGE.md)
- **Runtime limits** — [Complete guide §Runtime Limits](../bloomx_docs.md) and [Language Reference](../../LANGUAGE.md)
- **REPL** — [Complete guide §17](../bloomx_docs.md), [Language Reference](../../LANGUAGE.md)
- **Performance tips** — [Complete guide §18](../bloomx_docs.md)
- **Calling C libraries (FFI)** — [Complete guide §20](../bloomx_docs.md)
- **Embedding BloomX in a C program** — [Embedding guide](../EMBEDDING.md)
- **Examples** — `../../examples/` (run any file with `./bloomx examples/<path>.bx`)
- **CLI status / constellation hook** — [Project README](../../README.md)
- **Optional graphics shim** — [Graphics limits](../GFX_LIMITS.md) and [FFI gfx shim](../FFI_GFX_SHIM.md)

## Not here

Architecture overview, VM internals, opcode list, build/test gates,
JIT/SJIT design, and the hardening/audit reports are developer
documentation and are not part of this release package.
