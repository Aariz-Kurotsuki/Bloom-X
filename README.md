# BloomX

A bytecode-compiled scripting language built from scratch in C.
Designed to run fast on weak and old hardware.

[![Version](https://img.shields.io/badge/version-1.5.1.0-blue)](https://github.com/Aariz-Kurotsuki/Bloom-X/releases/latest)
[![License](https://img.shields.io/badge/license-BXL--1.0-blue)](#license)
[![Platform](https://img.shields.io/badge/platform-linux%20%7C%20macos%20%7C%20windows-lightgrey)](#install)

## Install

### Linux
Download `BloomX-1.5.1.0-x86_64.AppImage` from the [latest release](https://github.com/Aariz-Kurotsuki/Bloom-X/releases/latest), then:

```bash
chmod +x BloomX-1.5.1.0-x86_64.AppImage
./BloomX-1.5.1.0-x86_64.AppImage --install
source ~/.bashrc
bloomx --version
```

Or install from source — see [CONTRIBUTING.md](CONTRIBUTING.md).

### macOS
No Homebrew formula is published yet. Build from source — see [CONTRIBUTING.md](CONTRIBUTING.md).

### Windows
Download `BloomX-1.5.1.0-Setup.exe` from the [latest release](https://github.com/Aariz-Kurotsuki/Bloom-X/releases/latest) and run the installer.

## Quick Look
```
// Scoped local binding with letx
letx outer: 10
if true: [
    letx outer: 20   // shadows outer, doesn't touch it
    write(outer)      // 20
]
write(outer)          // 10

// Smart push operator (:>) — lists and maps
letx list: /[1, 2, 3]
(4) :> list           // list → [1, 2, 3, 4]
func greet(s) -> any: [ <~ </"Hello {s}"/> ]
(</"[{list.len(list)}]: {greet("Kuro")}"/>) :> list
write(list)           // [1, 2, 3, 4, "[4]: Hello Kuro"]

// Computed goto and string interning under the hood — ~8% faster VM
// v1.0.1.0: letx, :> and the fast VM — v1.3.0.0: whole-loop native JIT for cycle while
```
## Documentation

- [Language Reference](bloomx/LANGUAGE.md) — syntax, types, builtins, stdlib
- [Full Documentation](bloomx/docs/bloomx_docs.md) — complete language guide

## Graphics

The optional SDL shim (`shim/libbxgfx.so`, demoed by `examples/06-ffi/gfx_*.bx`)
draws windows in software on one CPU core: no GPU path and no vsync. AURORA's
full-detail 160×100 tile grid runs at roughly 18 FPS on the sandbox VM, so the
scene has an explicit `--quality high|balanced|fast` switch plus `--step N`
(1..20) for custom tile steps (about 18 / 90 / 55 / 110 FPS measured
headless for high / step 3 / balanced / fast) and a HUD showing the real
render grid and FPS; nothing lowers resolution silently. It is not built by `make` and not needed
to run BloomX programs. Full details:
[Graphics limits](bloomx/docs/GFX_LIMITS.md).

## Integration

BloomX is a node in the local constellation: file-based, with no daemon,
broker or network call.

- **Publishes:** `~/.local/state/bloomx/status.json` (schema 1: `project`,
  `version`, `status`, `platform`, `pid`, `updated`), written atomically by
  `bloomx --status`. Location overrides: `BLOOMX_STATE_DIR`, then
  `XDG_STATE_HOME/bloomx`.
- **Consumes:** nothing required. `bloomx --status` optionally lists neighbours
  that publish `<name>/status.json` next to it under the state directory or
  `~/.cache-mango/<name>/`. A neighbour such as `bloomx-zoo` that has no
  status file, or is missing entirely, is simply not listed.
- **Hook:** `bloomx --status --json` — one JSON line for status bars,
  launchers or theme pickers. Exits 0 even when no state location exists;
  publish problems go to stderr.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for build instructions and repo layout.

## License

Bloom-X is source-available under the [Bloom-X Community License (BXL-1.0)](LICENSE).
Personal, educational and research use, internal business use, and building or selling
applications and services with Bloom-X (including commercial ones) are permitted without
charge. Selling or commercially redistributing Bloom-X itself as a standalone language,
runtime, package or developer tool requires the Copyright Holder's prior written permission.
See `LICENSE` for the full terms.
