# Contributing to BloomX

## Requirements

- **gcc** — C99 compiler
- **make** — build tool
- **libm** — math library (standard on Linux/macOS)
- **mingw-w64** — for Windows cross-compilation
- **nsis** — for Windows installer (`makensis`)

## Build from Source

```bash
git clone https://github.com/Aariz-Kurotsuki/Bloom-X.git
cd Bloom-X/bloomx
make
./bloomx yourscript.bx
```

Other make targets:

```bash
make debug    # Debug build with AddressSanitizer
make test     # Run the test suite
make bench    # Run benchmarks
make clean    # Remove build artifacts
```

## Repo Structure

| Path | Contents |
|---|---|
| `bloomx/src/` | C source — lexer, parser, compiler, VM, environment |
| `bloomx/stdlib/` | Standard library written in BloomX (`.bx` files) |
| `bloomx/examples/` | Example scripts organized by topic |
| `bloomx/assets/` | Icons, MIME type definitions, branding |
| `bloomx/docs/user/` | User documentation (language, syntax, stdlib, FFI usage) |
| `bloomx/docs/dev/` | Developer documentation (architecture, VM internals, testing, design/hardening reports) |
| `bloomx-extension/` | VSCodium / VS Code syntax extension |
| `packaging/` | AppImage, Homebrew, and Windows build scripts |
| `install.sh` | System-wide install from source |
| `uninstall.sh` | Clean removal of installed files |

## Running Tests

```bash
cd bloomx
make test
```

This compiles the binary and runs every `.bx` file in `examples/`. Files starting with `error_` or `test_error` are expected to fail — the interpreter must report an error without crashing. All other files must run without errors.

## Submitting Changes

1. Fork the repository
2. Create a branch: `git checkout -b feature/your-change`
3. Make your changes
4. Run `make test` — all tests must pass
5. Push and open a pull request with a clear description

Keep changes focused. One feature or fix per branch.
