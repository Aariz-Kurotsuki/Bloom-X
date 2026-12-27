# bxgfx — SDL2 graphics shim over the Gate 3a FFI

`shim/libbxgfx.so` is a small hand-written C library that lets BloomX open a
window, draw pixels/rectangles and poll flattened events using **only** the
Gate 3a FFI shapes: opaque `handle`, `int32`, `str`, `out` parameters,
`handle consumes`, and `none`. No SDL type, pointer, struct or callback ever
crosses the boundary. It is the first real consumer of Gate 3a and the demo
under `examples/06-ffi/gfx_*.bx`. Inside native JIT loop sites, plain handle
calls (`fill_rect`, `clear`, `draw_pixel`, `present`, `get_pixel`,
`inject_event`) are compiled natively with inline handle resolution (see
"Engine coverage" below).

## Build and run

Requires SDL2 development files (`pkg-config sdl2`; installed here:
SDL2 2.32.76). The shim is not part of `make all` — it is built per platform
and is opt-in:

```
make shim                 # -> shim/libbxgfx.so  (delegates to make -C shim all)
make test-ffi-gfx         # C selftest + BloomX end-to-end, VM-only and
                          # ASan/UBSan leak-checked lane
make -C shim asan-selftest   # standalone C driver under ASan/UBSan
```

The `.so` is resolved relative to the process working directory, so run the
examples from the repository root:

```
SDL_VIDEODRIVER=dummy ./bloomx examples/06-ffi/gfx_demo.bx   # headless smoke test
./bloomx examples/06-ffi/gfx_paint.bx                        # real display (Esc / close to exit)
./bloomx examples/06-ffi/gfx_play.bx                         # real display (drag / Space / Esc)
./bloomx examples/06-ffi/gfx_aurora.bx                       # real display (flagship scene)
SDL_VIDEODRIVER=dummy ./bloomx examples/06-ffi/gfx_aurora.bx \
    --save aurora.ppm --t 2.4                                # deterministic PPM snapshot
./bloomx examples/06-ffi/gfx_aurora.bx --quality fast        # 40x25 render grid
./bloomx examples/06-ffi/gfx_aurora.bx --step 3              # 54x34 tiles of 12x12 px
```

`gfx_demo.bx` is headless-safe and is what the automated suite runs. On a
real display it may report a live mouse-move event (`empty= 1 kind= 3`); the
exact expected output is for `SDL_VIDEODRIVER=dummy`. `gfx_paint.bx` is an
interactive mouse painter and `gfx_play.bx` is an interactive demo whose
window/events come from SDL2 and whose animated motion comes from C `libm`
(`sin`/`cos`, second foreign library); both are only parse-checked by the
suite (`--check`).

`gfx_aurora.bx` is the flagship scene: a 160x100 logical grid drawn to a
640x400 window as an aurora curtain reflected in a mirror lake, with a moon,
stars, a lantern-lit boat, fireflies and click ripples. It uses every shim
function (`create_window`, `clear`, `fill_rect`, `draw_pixel`, `present`,
`poll_event`, `inject_event`, `get_pixel`, `destroy_window consumes`) and all
four `libm_bridge.bx` calls (`sin`, `cos`, `sqrt`, `pow`). Interactive keys:
Space pauses, `C` cycles Emerald/Solar/Cryo palettes, `R` clears ripples,
clicks drop ripples, Esc/close quits. `--save out.ppm` runs a deterministic
two-frame headless snapshot (injecting mouse move/down/up through
`inject_event`, then reading the real framebuffer back through `get_pixel`
into an ASCII P3 PPM); `--t <seconds>` sets the scene time.

`--quality high|balanced|fast` (default `high`) chooses the sky/water render
grid: 160×100 tiles of 4×4 px, 80×50 tiles of 8×8 px, or 40×25 tiles of
16×16 px. For finer control, `--step N` (integer 1..20) sets a custom tile
step directly (tile size is `4*N` px; the reported grid is rounded up, e.g.
`--step 3` → 54×34 tiles of 12×12 px) and overrides `--quality` regardless of
flag order. The moon, stars, boat, fireflies, ripples, title and HUD stay at
full detail. The startup line reports the active quality and effective render
grid, and the HUD prints the quality letter (`H`/`B`/`F`, or `S<N>` for
`--step`), grid and measured FPS (sampled over ~500 ms; snapshot mode shows
`0FPS` because it renders two frames immediately). An unknown or missing
value exits with status 2 and a clear message. There is no adaptive scaling:
the default `high` snapshot keeps the exact pixels checked by the suite. The
suite runs `--check`, the snapshot lane, balanced/fast/`--step` snapshots and
bad/missing `--quality`/`--step` inputs. All four `gfx_*` demos are skipped
by `make test` via the `gfx_*` glob.

## API

Declared in `shim/bxgfx.h`; BloomX declarations in
`examples/06-ffi/gfx_bridge.bx`:

```bloomx
foreign "shim/libbxgfx.so": [
  func create_window(w: int32, h: int32, title: str) -> handle
  func draw_pixel(win: handle, x: int32, y: int32, color: int32) -> none
  func fill_rect(win: handle, x: int32, y: int32, w: int32, h: int32, color: int32) -> none
  func clear(win: handle, color: int32) -> none
  func present(win: handle) -> none
  func poll_event(win: handle, kind: out int32, a: out int32, b: out int32) -> int32
  func destroy_window(win: handle consumes) -> none
  func get_pixel(win: handle, x: int32, y: int32) -> int32
  func inject_event(win: handle, kind: int32, a: int32, b: int32) -> int32
]
```

The first seven are the proposed shim surface (§8 of
`docs/archive/ffi/FFI_GATE3A_PROPOSAL.md`). `get_pixel` and `inject_event` are documented
helpers for read-back and headless scripting; they use the same flat shapes.

### Windows and pixels

* `create_window` validates `w`,`h` in `1..8192` and `w*h <= 16777216`
  pixels; on any failure (bad size, no display, SDL error) it returns `NULL`,
  which BloomX turns into `none`. SDL is initialised lazily on the first
  create; if that first init fails it is rolled back.
* Each window owns a private ARGB8888 pixel buffer initialised to opaque
  black and an ARGB8888 surface wrapping it. `present` blits that buffer to
  the window surface in software and updates the window. No renderer /
  OpenGL / GPU path is used: `SDL_CreateRenderer` and hardware-accelerated
  window surfaces make sdl2-compat/SDL3 load GLX/Mesa on real displays, and
  Mesa cannot be loaded into a statically linked BloomX binary (the default
  release build), so the shim sets `SDL_HINT_FRAMEBUFFER_ACCELERATION` to
  `software` before `SDL_Init` unless the user already set the hint.
  Window-surface blitting then works in static and dynamic builds and under
  the dummy video driver.
* Colours are `int32` `0xRRGGBB`; the high byte is masked off. (BloomX has no
  hex literals, so `.bx` files write colours in decimal with the hex value in
  a comment.)
* `draw_pixel` and `fill_rect` clip to the window and ignore NULL; `clear`
  fills the whole buffer. `get_pixel` returns `0xRRGGBB`, or `-1` for NULL or
  out-of-range coordinates.
* `destroy_window` retires the handle through Gate 3a `consumes`. It is
  idempotent as a C function (NULL no-op), but BloomX rejects a second call on
  an already-retired token before reaching C. When the last window is
  destroyed the shim calls `SDL_Quit`; the next `create_window` re-inits.
* No BloomX memory pointer is ever stored by the shim. All calls must be made
  from one thread (SDL's requirement).

### Events (`poll_event` / `inject_event`)

`poll_event` returns 1 and fills the three `out int32` cells, or 0 with all
three zeroed. Event kinds:

| kind | meaning | `a` | `b` |
|---:|---|---|---|
| 0 | none (return value 0) | 0 | 0 |
| 1 | key down | `SDL_Keycode` (27 Esc, 32 Space, ...) | key modifiers |
| 2 | key up | `SDL_Keycode` | key modifiers |
| 3 | mouse move | x | y |
| 4 | mouse down | x | y |
| 5 | mouse up | x | y |
| 6 | close | 0 | 0 |

Key repeats are ignored; mouse button identity is not distinguished. Each
window has a pending queue capped at 64 events. Events addressed to another
known window are queued there; events with an unknown or zero window id
(`SDL_QUIT`, synthetic events) are delivered to the polling window.
`inject_event` queues a synthetic event (kind `1..6`) with no SDL involvement
and returns 1, or 0 for an invalid kind, NULL window or full queue.
Internally polling uses `SDL_PumpEvents()` + `SDL_PeepEvents(GETEVENT)`
because `SDL_PollEvent` was observed to intermittently return 0 for an
already-queued event in this SDL build.

### Engine coverage (native JIT vs VM)

* **Native in JIT loop sites** (Gate 3a handle lift; the handle must be a
  handle parameter variable or `none`, which is the usual shim shape):
  * `get_pixel(win, x, y) -> int32` and `inject_event(win, kind, a, b) ->
    int32` are scalar-returning calls: the loop JIT emits a direct inline
    SysV call to the shim symbol and validates/resolves the handle token
    inline (index, liveness, generation) with a cold block for errors.
  * `fill_rect`, `draw_pixel`, `clear` and `present` return `none`, so the
    loop JIT emits native code through the `ffi_jit_call` helper (argument
    staging and inline handle resolution happen in the compiled loop; the
    helper performs copy-in, errno bookkeeping and the SysV call).
  * Function-body sites and `BLOOMX_JIT_FLOAT=0` builds decline these calls
    to the VM, and a loop containing any VM-only call (see next point)
    declines as a whole.
* **VM-only** (the loop/function site declines; the VM executes the call
  with identical results): `poll_event` (`out int32` parameters),
  `destroy_window` (`handle consumes`), and `create_window` (`str` argument
  with a `handle` return). For example, `gfx_aurora.bx`'s frame loop polls
  events through `poll_event`, so that outer loop runs on the VM while the
  heavy sky/water/tile loops inside `draw_sky`/`draw_water` etc. are separate
  native JIT loop sites.

### Honest limits

* **Per-pixel FFI cost:** every `draw_pixel`/`fill_rect` call still crosses
  the FFI boundary, but in a native JIT loop that is now tens of nanoseconds
  (microbench best of 2: `fill_rect` 86 ns, `draw_pixel` 23 ns, `get_pixel`
  10 ns; the old VM path was ~558/472/445 ns). The software pixel work in
  the shim and the per-tile maths remain on one CPU core, so bulk drawing
  should still use `fill_rect`/`clear` rather than per-pixel loops. A bulk
  blit would be the trigger for Gate 3a-2 `in T` pointers.
* Packaging: the `.so` must be built and shipped per platform/architecture
  with SDL2 available at build time; it is not embedded in the BloomX binary.
* Text/fonts, audio and 3D are not part of this shim.
* The shim shuts SDL down when the last window is destroyed. `SDL_Quit` is
  the classic "untracked free": handles retired through `destroy_window` are
  caught by `consumes`, but a caller that keeps using anything after the last
  window is gone relies on the C side (NULL-safe) rather than BloomX tracking.
* Foreign library handles are process-lifetime: the runtime no longer
  `dlclose`s a library when the last `FfiFunc` referencing it is dropped.
  Unloading SDL when a script's globals are released made SDL's own
  process-wide state vanish under the runtime and leak checkers; keeping the
  handle open is the stable, boring behaviour (same as most FFI runtimes).

## Tests

* `shim/bxgfx_selftest.c` — standalone C driver (113 checks): window sizes,
  pixel/rect clipping, colour masking, multi-window isolation, pending queue
  and per-window routing, SDL event flattening (keys, repeats ignored, mouse,
  close, quit), inject validation, `SDL_Quit` + re-init. Run under
  `SDL_VIDEODRIVER=dummy`, both plain and with `make -C shim asan-selftest`
  (leak-clean).
* `tools/gfxbench/` — graphics shim benchmark (BloomX FFI vs C direct vs
  Python ctypes over the same `shim/libbxgfx.so`, SDL dummy driver; checksums
  must agree). Run with `make bench-gfx`.
* `tools/bxgfx_test.py` — BloomX end-to-end suite (18 checks in the full
  lane): shipped `gfx_demo.bx` from the project root, `--check` on
  `gfx_paint.bx`, `gfx_play.bx` and `gfx_aurora.bx`, `gfx_aurora.bx`
  headless snapshot (injected events, read-back and exact PPM pixels),
  balanced/fast `--quality` snapshots with declared render grid, rejection of
  unknown/missing `--quality` values, `--step N` grid/override snapshots and
  rejection of bad/missing `--step` values, core pixel/ event/fault/`consumes`
  script with exact stdout, declaration rejection, catchable type fault,
  JIT/SJIT decline stats for a loop containing `poll_event` (out parameters
  force the whole loop to the VM), `.bxc` cold/warm parity, `help()`,
  VM-only vs default byte-for-byte parity (which covers the native handle-
  call loops for `fill_rect`/`get_pixel`/`inject_event`), and the ASan/UBSan
  BloomX + instrumented shim lane (identical output, zero errors, zero
  leaks). Wired as `make test-ffi-gfx`.

Verified in this workspace: prebuilt C selftest 113/113 (plain and ASan);
`bxgfx_test.py` 17/0 with the release binary plus a fresh VM-only build
(this sandbox has no `pkg-config`/SDL headers, so the shim and the ASan
shim lane could not be rebuilt here; the full lane is 18 checks when SDL2
development files are present). The release binary's AURORA snapshot is
byte-identical to the saved reference PPM, and the 20-frame sky+water
benchmark agrees with C/Python/Bun on checksum `17506202` and
full-framebuffer hash `207297509` (BloomX 2.18 ms/frame vs C 0.91 ms/frame
headless on this sandbox, December 2026). `gfx_demo.bx` and `gfx_play.bx` also run
under the real X11 display (`DISPLAY=:0`) with the default `-static`
release binary.
