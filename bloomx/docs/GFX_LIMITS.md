# Graphics limits (the SDL shim, `shim/libbxgfx.so`)

BloomX is a scripting language, not a game engine. It can draw a window only
through the optional **bxgfx** shim, a small hand-written C library that sits
on top of the normal FFI (`docs/FFI_GFX_SHIM.md`). The demos in
`examples/06-ffi/gfx_*.bx` (including the AURORA scene) use it.

This page says plainly what that shim can and cannot do, so nobody is
surprised when a scene runs slower than a commercial game.

## What it is

- A software 2D framebuffer: the shim owns an ARGB8888 pixel buffer per
  window. BloomX scripts paint it with `fill_rect`, `draw_pixel` and `clear`,
  read it back with `get_pixel`, and `present` blits it to the window in
  software. There is no renderer, OpenGL, GPU or vsync path.
- Opt-in: it is not built by `make`, not loaded unless a script declares
  `foreign "shim/libbxgfx.so"`, and not needed to run BloomX programs.
- One core, one thread: the shim starts no worker threads. The statically
  linked BloomX binary cannot safely load a fresh `pthread` runtime through a
  shim, and option B for v1.5.1.1 keeps the release binary fully static with
  zero extra dependencies.

## Known limits

| Limit | What it means in practice |
| --- | --- |
| **Software cost grows with draw calls** | Every tile, line and pixel is a BloomX → FFI call. In hot JIT loops the shim's handle calls are lifted into native code (`fill_rect`, `draw_pixel`, `clear`, `present` via the JIT's `ffi_jit_call` helper; `get_pixel`, `inject_event` as direct inline calls), with the handle token validated/resolved inline; calls using `out`/`consumes` (`poll_event`, `destroy_window`) or `handle` + `str` (`create_window`) still run on the VM. AURORA's full-detail frame is about 17,300 `fill_rect`/`draw_pixel` cells; in a hot JIT loop a `fill_rect` call is about 86 ns and `draw_pixel` about 23 ns, versus roughly 0.5 µs on the VM path. |
| **Frame rate depends on the loop and the quality setting** | Measured headless on this 2-core Linux sandbox (SDL dummy video driver, pure 20-frame render loop with the current release binary, December 2026, noisy ±5–10%): **high** (160×100 tiles of 4×4 px) ≈ 3.2–3.5 ms/frame (≈290–310 FPS); **`--step 3`** (54×34 tiles of 12×12 px) ≈ 2.3–2.8 ms/frame; **balanced** (80×50 tiles of 8×8 px) ≈ 2.45–2.63 ms/frame; **fast** (40×25 tiles of 16×16 px) ≈ 2.34–2.47 ms/frame. These are pure-render numbers (events polled, no pacing sleep); the interactive demo additionally sleeps 12 ms per frame, so its on-screen FPS is capped around 60–66. Before the native handle-call JIT lift the same pure loop ran at ~53–56 ms/frame (≈18 FPS). The `--save` snapshot lane additionally spends time exporting a PPM and is not a frame-rate measure. |
| **No silent adaptive resolution** | Quality is explicit: `gfx_aurora.bx --quality high\|balanced\|fast` (default `high`) or fine-tuned `--step N` (1..20, overrides `--quality`). The startup line prints the active quality and effective render grid, and the on-screen HUD shows the quality letter (`H`/`B`/`F` or `S<N>`), render grid and measured FPS. Nothing lowers resolution behind your back. |
| **No GPU path** | All blending, reflection and gradient maths run on the CPU too, serialised on one core. |
| **Software presentation** | `present` is a plain pixel blit to the window surface. There is no vsync and no GPU compositing, so tearing or uneven pacing is possible on some displays. |
| **Not a real-time 3D API** | The shim exposes windows, pixels, rectangles, synthetic events and a pixel read-back — not meshes, shaders, textures, fonts or audio. AURORA carries its own tiny 5×7 pixel font for its title and HUD. Scenes are ordinary BloomX scripts drawing into a pixel grid. |

`docs/FFI_GFX_SHIM.md` is the technical reference for the API and for the
headless (`SDL_VIDEODRIVER=dummy`) test lane.

## Is that fast or slow? (cross-language comparison)

`tools/gfxbench/` measures the same shim from several languages on this
sandbox VM (SDL dummy driver, December 2026). `make bench-gfx` runs the
per-call micro benchmark (best of 3):

| call | BloomX | C direct | Python ctypes | Bun `bun:ffi` |
| --- | --- | --- | --- | --- |
| `fill_rect` | 86 ns | 60 ns | 1210 ns | 74 ns |
| `draw_pixel` | 23 ns | 4 ns | 835 ns | 20 ns |
| `get_pixel` | 10 ns | 5 ns | 740 ns | 23 ns |
| `present` (640×480) | 0.52 ms | 0.52 ms | 0.53 ms | 0.51 ms |

(Refreshed December 24 2026, best of 2, SDL dummy driver. BloomX's loops now
compile these handle calls in the native JIT; the previous VM-path numbers
were 558 / 472 / 445 ns and 0.43 ms.)

`make bench-gfx-aurora` runs the actual AURORA sky+water hot path (20
full-detail frames, 16,000 `fill_rect` calls per frame; all four drivers
produce the same framebuffer checksum):

| driver | binding | ms/frame | FPS | vs C |
| --- | --- | --- | --- | --- |
| C (`-O2 -ffp-contract=off`) | direct link | 0.91 | 1100 | 1.0× |
| Bun 1.4 | `bun:ffi` | 2.73 | 367 | 3.0× |
| Python 3.11 | `ctypes` | 29.27 | 34 | 32× |
| BloomX (current release) | `foreign` FFI, native JIT loops | 2.18 | 458 | 2.4× |

(Refreshed December 24 2026 after the Gate 3a handle lift and JIT FFI work,
best of 2 runs; every driver agrees on checksum `17506202` and the
full-framebuffer hash `207297509`. Earlier `1.5.1.0` VM numbers were
44–49 ms/frame, 63–70× C.)

BloomX now runs the AURORA sky+water hot path at about **2.4× C** (about
2.2 ms/frame headless) instead of 63–70×: the per-tile arithmetic and the
handle-argument shim calls run in native JIT-compiled loops, with handle
tokens validated inline. The remaining gap is ordinary JIT float code versus
C `-O2`, the helper round trip for `-> none` calls (`fill_rect`/`clear`/
`present`), and the other scene elements outside sky+water. On this
sandbox C drives the shim at ~1,100 FPS, so the software shim is still not
the bottleneck; loops that contain a VM-only call such as `poll_event` (out
parameters) run their outer loop on the VM while the inner tile loops are
separate native JIT sites. The quality/`--step` knob and the band prefilter
reduce the number of painted cells.

## Getting more frames today

- **Use the quality switch or `--step N`.** On AURORA, `--quality balanced`
  cuts the number of sky/water tiles by about 3×, `--quality fast` by about
  7×, and `--step N` picks any tile step from 1 to 20 between them, with the
  moon, stars, boat, ripples and HUD still drawn at full detail.
- **Smaller windows mean fewer pixels** for generic shim scenes that draw
  directly in pixel coordinates.
- Prefer the **AURORA snapshot mode** (`--save out.ppm --t <seconds>`) for
  demos, tests and sharing — it renders deterministic frames with no timing
  pressure.
- Use the headless driver for automated checks:
  `SDL_VIDEODRIVER=dummy ./bloomx examples/06-ffi/gfx_demo.bx`.

## Status of the v1.5.1.1 graphics plan

The plan is in `docs/archive/planning/BACKLOG_1.5.1.1.md`:

- **M3 — quality switch (done).** `gfx_aurora.bx` accepts
  `--quality high|balanced|fast`, prints the effective render grid at startup,
  and draws the grid and measured FPS in the HUD. Default `high` keeps the
  exact snapshot pixels. The `bxgfx` suite covers balanced/fast snapshots and
  bad `--quality` values, plus the finer `--step N` option (custom grid,
  overrides `--quality`, bad/missing values exit 2).
- **M4 — threads/GPU decision (settled: option B, implementation done).**
  Keep BloomX fully static with zero extra dependencies and no dynamic build.
  Instead of threads or GPU, the single-threaded AURORA loop was made cheaper:
  row base colours are pre-rounded once per row, cells outside the aurora
  bands and moon road reuse that colour, per-column lookups and
  `num.round(MOON_X)` are hoisted out of the hot loops, and a conservative
  per-column vertical band prefilter skips aurora maths in sky/water cells
  where both ribbons contribute exactly zero. The full-detail PPM is
  byte-identical and the 20-frame headless render dropped from about 1.37–1.44 s
  to about 1.07–1.12 s (~22–26% faster overall). Those M4 figures predate the
  native handle-call JIT lift; with the current build the same pure 20-frame
  render loop takes about 65–70 ms total (≈3.2–3.5 ms/frame). The public
  shim API is unchanged.

Kid version: BloomX paints every picture by hand, alone, with no help from
the graphics card. Full detail is slower than a game on purpose. We gave the
player an honest "prettier / smoother" knob (high, balanced, fast, plus a
custom step 1–20) and a HUD that shows the real grid and frame rate. We also
made the full-detail painting about a quarter cheaper without changing a
single pixel.
