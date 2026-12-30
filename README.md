<p align="center">
  <img src="bloomx/assets/branding/logo.png" alt="BloomX logo" width="180">
</p>

<h1 align="center">BloomX</h1>

<p align="center">
  <strong>A small, fast scripting language built from scratch in C.</strong><br>
  Bytecode-compiled · zero runtime dependencies · made for old and resource-constrained hardware.
</p>

<p align="center">
  <a href="https://github.com/Aariz-Kurotsuki/Bloom-X/releases/latest"><img alt="Version" src="https://img.shields.io/badge/version-1.6.2.5-blue"></a>
  <a href="#license"><img alt="License" src="https://img.shields.io/badge/license-BXL--1.0-blue"></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-linux%20%7C%20macOS%20%7C%20windows-lightgrey">
  <img alt="Core language" src="https://img.shields.io/badge/core-C99-555555">
</p>

---

BloomX is a bytecode-compiled, dynamically typed scripting language written from
scratch in C99 — lexer, parser, compiler, stack VM, whole-loop JIT, standard
library and FFI all live in one small binary that starts instantly and needs
nothing at runtime.

It is not trying to be Python or Lua. Every design decision favours
unambiguous syntax, predictable performance and code that stays readable at a
glance.

## Why BloomX

- **Fast where it matters** — computed-goto VM dispatch, string interning and a
  whole-loop native JIT for `cycle while` loops, built to stay usable on weak
  and old machines.
- **A syntax with no ambiguity** — `[ ... ]` blocks, no semicolons, `<|` / `|>`
  for comparisons, `<~` to return, `:>` to push into a list or map.
- **Batteries included** — the standard library is written in BloomX itself:
  `math`, `list`, `str`, `time`, `io`, `os`, `json`, `proc`, and `sigil` — a
  pure-BloomX crypto module (SHA-256, HMAC-SHA256, HKDF-SHA256, ChaCha20,
  Poly1305, ChaCha20-Poly1305, XChaCha20-Poly1305).
- **Talk to C when you need to** — a built-in FFI calls native libraries
  directly, with an optional software-rendered SDL graphics shim.
- **Tooling that stays out of the way** — REPL, `--check`, `--debug`,
  `--profile`, a compiled-program cache and a one-line `--status --json` hook.
- **Editor support** — syntax extension for VS Code / VSCodium in
  [`bloomx-extension/`](bloomx-extension/).

## Quick look

```bloomx
letx name: "Kuro"
write(</"Hello, {name}!"/>)          // interpolated string

func add(a: int, b: int = 2) -> int: [
    <~ a + b                          // <~ returns a value
]

letx nums: /[1, 2, 3]
(add(3, 4)) :> nums                   // push into → /[1, 2, 3, 7]

letx total: 0
cycle each n in nums: [
    total = total + n
]

if total |> 10: [
    write(total)                      // 13
    write("big")                      // |> is "greater than"
]
```

Run it with `./bloomx/bloomx script.bx`:

```text
Hello, Kuro!
13
big
```

## Install

### Build from source

Requires `gcc` and `make` (Linux, macOS, or Windows via MinGW/WSL):

```bash
git clone https://github.com/Aariz-Kurotsuki/Bloom-X.git
cd Bloom-X/bloomx
make
./bloomx --version
```

Or install system-wide from the repository root — binary, stdlib and shell
completion:

```bash
./install.sh
```

### Prebuilt packages

Linux AppImage and Windows installer builds are published on the
[releases page](https://github.com/Aariz-Kurotsuki/Bloom-X/releases); their
build scripts live in [`packaging/`](packaging/).

## Documentation

| Document | What it covers |
|---|---|
| [User guide](bloomx/docs/user/README.md) | Start here — a map of everything you need to write BloomX programs |
| [Introduction](bloomx/docs/user/01-introduction.md) | What BloomX is and why it exists |
| [Syntax sheet](bloomx/docs/user/02-syntax.md) | Every statement, operator, literal and keyword on one page |
| [Language reference](bloomx/LANGUAGE.md) | Types, operators, strings, lists, maps, control flow, functions, stdlib, modules, limits, REPL |
| [Complete guide](bloomx/docs/bloomx_docs.md) | Long-form guide: stdlib, performance, FFI usage, graphics |
| [Embedding](bloomx/docs/EMBEDDING.md) | Using `libbloomx.a` from a C/C++ host: API, values, capabilities, limits |
| [FFI](bloomx/docs/FFI_STAGE1.md) · [Graphics shim](bloomx/docs/FFI_GFX_SHIM.md) · [Graphics limits](bloomx/docs/GFX_LIMITS.md) | Calling C libraries and the optional graphics shim |
| [Contributing](CONTRIBUTING.md) | Build targets, repo layout, submitting changes |

## Repository layout

| Path | What's inside |
|---|---|
| `bloomx/src/` | The language itself — lexer, parser, compiler, VM, JIT, SJIT, FFI, embedding API |
| `bloomx/stdlib/` | Standard library written in BloomX |
| `bloomx/examples/` | Runnable examples organised by topic |
| `bloomx/docs/` | User guide, complete guide, embedding guide, FFI and graphics notes |
| `bloomx-extension/` | VS Code / VSCodium extension |
| `packaging/` | AppImage and Windows installer build scripts |
| `install.sh`, `uninstall.sh` | System-wide install and clean removal |

## Contributing

Bug reports, fixes, docs improvements and examples are welcome — see
[CONTRIBUTING.md](CONTRIBUTING.md). Run `make test` before opening a pull
request.

## License

BloomX is source-available under the [Bloom-X Community License (BXL-1.0)](LICENSE),
a custom license (not OSI-approved open source). You can use, modify and
distribute it, including inside personal, educational, research, internal
business and commercial products; selling or redistributing BloomX itself on a
standalone basis requires the Copyright Holder's prior written permission.
See [`LICENSE`](LICENSE) for the full terms.
