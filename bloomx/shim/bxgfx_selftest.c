/* bxgfx_selftest.c — standalone C selftest for the flat SDL2 graphics shim.
 *
 * Exercises the public API contract in bxgfx.h without BloomX: window
 * creation/validation, pixel drawing and clipping, event flattening and
 * queue limits, NULL tolerance, two-window isolation and clean teardown.
 * Run headless with SDL_VIDEODRIVER=dummy (the Makefile targets do this).
 */
#include "bxgfx.h"

#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, label) do {                                             \
    g_checks++;                                                             \
    if (!(cond)) {                                                          \
        g_fails++;                                                          \
        fprintf(stderr, "  FAIL  %s (line %d)\n", (label), __LINE__);       \
    }                                                                       \
} while (0)

int main(void)
{
    BxGfxWindow *win, *w2;
    int kind, a, b, i;

    /* ── argument validation and NULL tolerance ── */
    CHECK(create_window(0, 10, "bad") == NULL, "zero width rejected");
    CHECK(create_window(10, 0, "bad") == NULL, "zero height rejected");
    CHECK(create_window(-4, 10, "bad") == NULL, "negative width rejected");
    CHECK(create_window(9000, 10, "bad") == NULL, "oversized width rejected");

    destroy_window(NULL);
    draw_pixel(NULL, 0, 0, 0xFFFFFF);
    fill_rect(NULL, 0, 0, 4, 4, 0xFFFFFF);
    clear(NULL, 0xFFFFFF);
    present(NULL);
    CHECK(get_pixel(NULL, 0, 0) == -1, "get_pixel(NULL) == -1");
    kind = a = b = 77;
    CHECK(poll_event(NULL, &kind, &a, &b) == 0 &&
          kind == 0 && a == 0 && b == 0, "poll_event(NULL) zeros out-params");
    CHECK(inject_event(NULL, 1, 0, 0) == 0, "inject_event(NULL) == 0");

    win = create_window(10, 10, NULL);
    CHECK(win != NULL, "NULL title accepted");
    destroy_window(win);

    /* ── window creation, clear, draw, clipping ── */
    win = create_window(64, 48, "selftest");
    CHECK(win != NULL, "create 64x48 window");
    if (!win) {
        fprintf(stderr, "bxgfx selftest: %d/%d passed (%d failed)\n",
                g_checks - g_fails, g_checks, g_fails);
        return 1;
    }

    CHECK(get_pixel(win, 0, 0) == 0, "initial pixel is black");
    clear(win, 0x112233);
    CHECK(get_pixel(win, 0, 0) == 0x112233, "clear top-left");
    CHECK(get_pixel(win, 63, 47) == 0x112233, "clear bottom-right");

    draw_pixel(win, 5, 6, 0xAABBCC);
    CHECK(get_pixel(win, 5, 6) == 0xAABBCC, "draw_pixel writes pixel");
    CHECK(get_pixel(win, 6, 6) == 0x112233, "draw_pixel leaves neighbours");
    draw_pixel(win, -1, 0, 0xFFFFFF);
    draw_pixel(win, 64, 0, 0xFFFFFF);
    draw_pixel(win, 0, -1, 0xFFFFFF);
    draw_pixel(win, 0, 48, 0xFFFFFF);
    CHECK(get_pixel(win, -1, 0) == -1 && get_pixel(win, 64, 0) == -1,
          "out-of-range get_pixel == -1");
    CHECK(get_pixel(win, 0, 0) == 0x112233, "oob draw ignored");

    fill_rect(win, -2, -3, 10, 10, 0xFF0000);
    CHECK(get_pixel(win, 0, 0) == 0xFF0000, "fill_rect clipped top-left");
    CHECK(get_pixel(win, 7, 6) == 0xFF0000, "fill_rect inside corner");
    CHECK(get_pixel(win, 8, 6) == 0x112233, "fill_rect right edge");
    CHECK(get_pixel(win, 7, 7) == 0x112233, "fill_rect bottom edge");

    fill_rect(win, 60, 45, 100, 100, 0x00FF00);
    CHECK(get_pixel(win, 63, 47) == 0x00FF00, "fill_rect clipped bottom-right");
    fill_rect(win, 0, 0, 0, 4, 0xFFFFFF);
    fill_rect(win, 0, 0, 4, -1, 0xFFFFFF);
    CHECK(get_pixel(win, 0, 0) == 0xFF0000, "non-positive fill_rect is a no-op");

    present(win);
    CHECK(1, "present on dummy video does not crash");

    /* ── event flattening ── */
    kind = a = b = 99;
    CHECK(poll_event(win, &kind, &a, &b) == 0 &&
          kind == 0 && a == 0 && b == 0, "empty poll zeros out-params");
    CHECK(inject_event(win, 0, 0, 0) == 0, "event kind 0 rejected");
    CHECK(inject_event(win, 7, 0, 0) == 0, "event kind 7 rejected");
    CHECK(inject_event(win, 1, 32, 17) == 1, "inject key event");
    CHECK(inject_event(win, 3, 12, 34) == 1, "inject mouse move");
    CHECK(inject_event(win, 6, 0, 0) == 1, "inject close event");
    CHECK(poll_event(win, &kind, &a, &b) == 1 &&
          kind == 1 && a == 32 && b == 17, "poll key event flattened");
    CHECK(poll_event(win, &kind, &a, &b) == 1 &&
          kind == 3 && a == 12 && b == 34, "poll mouse event flattened");
    CHECK(poll_event(win, NULL, NULL, NULL) == 1, "poll with NULL out-pointers");
    CHECK(poll_event(win, &kind, &a, &b) == 0 &&
          kind == 0 && a == 0 && b == 0, "queue drained");

    /* ── queue capacity: 64 pending events, then reject ── */
    for (i = 0; i < 64; i++)
        CHECK(inject_event(win, 1, i, i + 100), "queue accepts 64 events");
    CHECK(inject_event(win, 1, 999, 999) == 0, "queue rejects 65th event");
    {
        int ok = 1;
        for (i = 0; i < 64; i++) {
            if (poll_event(win, &kind, &a, &b) != 1 ||
                kind != 1 || a != i || b != i + 100) ok = 0;
        }
        CHECK(ok, "queued events drained in order");
    }
    CHECK(poll_event(win, &kind, &a, &b) == 0, "queue empty after burst");

    /* ── out-parameter NULL combinations ── */
    CHECK(inject_event(win, 4, 7, 8) == 1, "inject mouse down");
    kind = a = b = -5;
    CHECK(poll_event(win, NULL, &a, &b) == 1 && a == 7 && b == 8,
          "poll with kind == NULL");
    CHECK(inject_event(win, 5, 7, 8) == 1, "inject mouse up");
    kind = a = b = -5;
    CHECK(poll_event(win, &kind, &a, NULL) == 1 &&
          kind == 5 && a == 7 && b == -5, "poll with b == NULL");

    /* ── two-window isolation ── */
    w2 = create_window(32, 24, "second");
    CHECK(w2 != NULL, "create second window");
    if (w2) {
        clear(w2, 0x00FF00);
        clear(win, 0x000001);
        CHECK(get_pixel(w2, 0, 0) == 0x00FF00, "second window keeps own pixels");
        CHECK(get_pixel(win, 0, 0) == 0x000001, "first window keeps own pixels");
        CHECK(get_pixel(w2, 31, 23) == 0x00FF00 &&
              get_pixel(w2, 32, 0) == -1, "second window bounds");
        inject_event(w2, 2, 65, 0);
        inject_event(win, 1, 27, 0);
        CHECK(poll_event(win, &kind, &a, &b) == 1 &&
              kind == 1 && a == 27, "first window gets its event");
        CHECK(poll_event(w2, &kind, &a, &b) == 1 &&
              kind == 2 && a == 65, "second window gets its event");
        destroy_window(w2);
        destroy_window(w2);   /* double destroy is a tolerated no-op */
        CHECK(get_pixel(win, 0, 0) == 0x000001, "first window survives teardown");
    }

    /* ── destroy all, then restart SDL cleanly ── */
    destroy_window(win);
    win = create_window(8, 8, "restart");
    CHECK(win != NULL, "re-create window after full teardown");
    if (win) {
        clear(win, 0x123456);
        CHECK(get_pixel(win, 7, 7) == 0x123456, "restarted window works");
        destroy_window(win);
    }

    printf("bxgfx selftest: %d/%d checks passed\n",
           g_checks - g_fails, g_checks);
    return g_fails == 0 ? 0 : 1;
}
