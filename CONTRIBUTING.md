# Contributing to BloomX

## Requirements

- **gcc** — C99 compiler
- **make** — build tool
- **libm** — math library (standard on Linux/macOS)

## Build from Source

```bash
git clone https://github.com/<your-account>/Bloom-X.git
cd Bloom-X/bloomx
make
./bloomx yourscript.bx
```

Other make targets:

```bash
make debug    # Debug build with AddressSanitizer + UBSan
make test     # Run the example/test suite
make bench    # Run benchmarks
make clean    # Remove build artifacts
```

## Repository Structure

| Path | Contents |
|---|---|
| `bloomx/src/` | C source — lexer, parser, compiler, VM, environment, JIT |
| `bloomx/stdlib/` | Standard library written in BloomX (`.bx` files) |
| `bloomx/examples/` | Example scripts organized by topic |
| `bloomx/benchmarks/` | Cross-language benchmark programs and runners |
| `bloomx/assets/` | Icons, MIME type definitions, branding |
| `docs/` | Handbook, language reference and full guide |
| `install.sh` | System-wide install from source |
| `uninstall.sh` | Clean removal of installed files |

## Documentation

Start at the [docs hub](docs/README.md). The [Language Reference](docs/LANGUAGE.md)
is the canonical reference for syntax and behaviour; update it when you change
or add language features.

## Running Tests

```bash
cd bloomx
make test
```

This compiles the binary and runs every `.bx` file in `examples/`. Files starting
with `error_` or `test_error` are expected to fail — the interpreter must report
an error without crashing. All other files must run without errors.

## Submitting Changes

1. Fork the repository
2. Create a branch: `git checkout -b feature/your-change`
3. Make your changes
4. Run `make test` — all tests must pass
5. Push and open a pull request with a clear description

Keep changes focused: one feature or fix per branch. Language and runtime changes
must not change existing error text, line/column positions or exit codes.
