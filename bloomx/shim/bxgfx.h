/* bxgfx — a small flat graphics shim for BloomX's Gate 3a FFI.
 *
 * The API deliberately uses only scalar values, opaque handles, out
 * parameters and one `consumes` destroyer, so it needs no structs and no
 * callbacks across the FFI boundary.  SDL2 is an implementation detail:
 * no SDL type, pointer or struct ever escapes this header/library.
 *
 * Safety contract:
 *  - Every BxGfxWindow * returned by create_window must be destroyed
 *    exactly once with destroy_window (in BloomX: declared `consumes`).
 *  - Functions tolerate NULL and out-of-range coordinates (no-op / -1).
 *  - All calls must happen on one thread (SDL's requirement).
 *  - The shim never retains a pointer given by BloomX.
 *
 * Colours are 0xRRGGBB integers (high byte ignored).  Pixels are stored in
 * a private ARGB8888 buffer owned by the shim; present() blits that buffer
 * to the window surface in software (no renderer/OpenGL path).
 */
#ifndef BXGFX_H
#define BXGFX_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BxGfxWindow BxGfxWindow;

/* Event kinds reported by poll_event and accepted by inject_event. */
enum {
    BXGFX_EV_NONE        = 0,
    BXGFX_EV_KEY_DOWN    = 1,
    BXGFX_EV_KEY_UP      = 2,
    BXGFX_EV_MOUSE_MOVE  = 3,
    BXGFX_EV_MOUSE_DOWN  = 4,
    BXGFX_EV_MOUSE_UP    = 5,
    BXGFX_EV_CLOSE       = 6
};

/* Create a w x h window.  NULL on failure (bad size, no display, SDL error).
 * Valid sizes are 1..8192 in each dimension with at most 16777216 pixels. */
BxGfxWindow *create_window(int w, int h, const char *title);

/* Destroy a window and its SDL resources.  NULL is a no-op.
 * When the last window is destroyed the shim shuts SDL down. */
void destroy_window(BxGfxWindow *win);

/* Write one pixel (x, y) with 0xRRGGBB colour; out-of-range is ignored. */
void draw_pixel(BxGfxWindow *win, int x, int y, int color);

/* Fill the rectangle (x, y, w, h), clipped to the window; colour 0xRRGGBB. */
void fill_rect(BxGfxWindow *win, int x, int y, int w, int h, int color);

/* Fill the whole window with 0xRRGGBB colour. */
void clear(BxGfxWindow *win, int color);

/* Blit the pixel buffer to the window surface and present it (software). */
void present(BxGfxWindow *win);

/* Read back a pixel as 0xRRGGBB, or -1 if out of range / win is NULL. */
int get_pixel(BxGfxWindow *win, int x, int y);

/* Poll one event for this window.
 * Returns 1 and fills *kind, *a, *b when an event is available, else 0
 * (all three set to 0).  kind is one of BXGFX_EV_*; a/b are:
 *   key down/up : a = SDL_Keycode (e.g. 27 Escape, 32 Space), b = key mod
 *   mouse move / down / up : a = x, b = y (button is not distinguished)
 *   close : a = 0, b = 0
 * Out pointers may be NULL (that value is discarded). */
int poll_event(BxGfxWindow *win, int *kind, int *a, int *b);

/* Test/scripting hook: queue a synthetic event into this window's pending
 * queue (no SDL involvement).  kind must be 1..6.  Returns 1 on success,
 * 0 on invalid kind, NULL window or full queue (64 pending events). */
int inject_event(BxGfxWindow *win, int kind, int a, int b);

#ifdef __cplusplus
}
#endif

#endif /* BXGFX_H */
