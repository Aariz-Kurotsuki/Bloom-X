/* bxgfx.c — SDL2-backed implementation of the flat BloomX graphics shim.
 * See bxgfx.h for the API contract.  One SDL_Window + a software surface
 * wrapping the private pixel buffer per window.  No renderer / OpenGL /
 * GPU path is used: present() blits to the window surface in software,
 * which also works when BloomX is statically linked. */
#include "bxgfx.h"

#include <SDL.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BXGFX_MAX_DIM      8192
#define BXGFX_MAX_PIXELS   16777216
#define BXGFX_PENDING_CAP  64

typedef struct {
    int kind;
    int a;
    int b;
} BxEvent;

struct BxGfxWindow {
    SDL_Window  *sdl_window;
    SDL_Surface *surface;   /* wraps pixels for blitting */
    uint32_t    *pixels;
    int           w;
    int           h;
    Uint32  window_id;

    BxEvent pending[BXGFX_PENDING_CAP];
    int     pending_head;
    int     pending_count;

    struct BxGfxWindow *next;
};

static BxGfxWindow *g_windows = NULL;
static int g_sdl_active = 0;

static BxGfxWindow *find_by_id(Uint32 id)
{
    BxGfxWindow *w;
    for (w = g_windows; w; w = w->next) {
        if (w->window_id == id) return w;
    }
    return NULL;
}

static int queue_push(BxGfxWindow *w, int kind, int a, int b)
{
    int idx;
    if (w->pending_count >= BXGFX_PENDING_CAP) return 0;
    idx = (w->pending_head + w->pending_count) % BXGFX_PENDING_CAP;
    w->pending[idx].kind = kind;
    w->pending[idx].a = a;
    w->pending[idx].b = b;
    w->pending_count++;
    return 1;
}

static int queue_pop(BxGfxWindow *w, int *kind, int *a, int *b)
{
    BxEvent *e;
    if (w->pending_count <= 0) return 0;
    e = &w->pending[w->pending_head];
    if (kind) *kind = e->kind;
    if (a) *a = e->a;
    if (b) *b = e->b;
    w->pending_head = (w->pending_head + 1) % BXGFX_PENDING_CAP;
    w->pending_count--;
    return 1;
}

static uint32_t pack_color(int color)
{
    return 0xFF000000u | ((uint32_t)color & 0x00FFFFFFu);
}

BxGfxWindow *create_window(int w, int h, const char *title)
{
    BxGfxWindow *win;
    SDL_Window *sw;
    SDL_Surface *ss;
    int we_inited = 0;
    size_t npix, i;

    if (w < 1 || h < 1 || w > BXGFX_MAX_DIM || h > BXGFX_MAX_DIM) return NULL;
    npix = (size_t)w * (size_t)h;
    if (npix > BXGFX_MAX_PIXELS) return NULL;
    if (!title) title = "";

    if (!g_sdl_active) {
        /* Pure software framebuffer: SDL3 (via sdl2-compat) otherwise
         * accelerates window surfaces through GLX/Mesa on real displays,
         * which cannot be loaded into a statically linked BloomX binary.
         * Respect an explicit user override if one is already set. */
        if (SDL_GetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION) == NULL)
            SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "software");
        if (SDL_Init(SDL_INIT_VIDEO) != 0) return NULL;
        g_sdl_active = 1;
        we_inited = 1;
    }

    sw = SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED,
                          SDL_WINDOWPOS_UNDEFINED, w, h, 0);
    if (!sw) goto fail;

    /* Software-only path: wrap the pixel buffer in an ARGB8888 surface and
     * blit it to the window surface on present.  Deliberately no
     * SDL_CreateRenderer: on real displays sdl2-compat/SDL3 probes
     * GLX/Mesa for a renderer, and Mesa cannot be loaded into a
     * statically linked BloomX binary.  The dummy video driver supports
     * window surfaces too, so headless tests exercise the same code. */
    win = (BxGfxWindow *)calloc(1, sizeof(*win));
    if (!win) {
        SDL_DestroyWindow(sw);
        goto fail;
    }
    win->pixels = (uint32_t *)malloc(npix * sizeof(uint32_t));
    if (!win->pixels) {
        free(win);
        SDL_DestroyWindow(sw);
        goto fail;
    }
    for (i = 0; i < npix; i++) win->pixels[i] = 0xFF000000u;

    ss = SDL_CreateRGBSurfaceWithFormatFrom(win->pixels, w, h, 32,
                                            w * 4,
                                            SDL_PIXELFORMAT_ARGB8888);
    if (!ss) {
        free(win->pixels);
        free(win);
        SDL_DestroyWindow(sw);
        goto fail;
    }

    win->sdl_window = sw;
    win->surface = ss;
    win->w = w;
    win->h = h;
    win->window_id = SDL_GetWindowID(sw);
    win->next = g_windows;
    g_windows = win;
    return win;

fail:
    if (we_inited && g_windows == NULL) {
        SDL_Quit();
        g_sdl_active = 0;
    }
    return NULL;
}

void destroy_window(BxGfxWindow *win)
{
    BxGfxWindow **p;
    if (!win) return;
    p = &g_windows;
    while (*p && *p != win) p = &(*p)->next;
    if (!*p) return; /* not one of ours / already destroyed */
    *p = win->next;

    SDL_FreeSurface(win->surface);
    free(win->pixels);
    SDL_DestroyWindow(win->sdl_window);
    free(win);

    if (g_windows == NULL && g_sdl_active) {
        SDL_Quit();
        g_sdl_active = 0;
    }
}

void draw_pixel(BxGfxWindow *win, int x, int y, int color)
{
    if (!win) return;
    if (x < 0 || y < 0 || x >= win->w || y >= win->h) return;
    win->pixels[(size_t)y * (size_t)win->w + (size_t)x] = pack_color(color);
}

void fill_rect(BxGfxWindow *win, int x, int y, int rw, int rh, int color)
{
    long long x0, y0, x1, y1;
    int yy;
    if (!win || rw <= 0 || rh <= 0) return;
    x0 = x;
    y0 = y;
    x1 = (long long)x + (long long)rw;
    y1 = (long long)y + (long long)rh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > win->w) x1 = win->w;
    if (y1 > win->h) y1 = win->h;
    if (x0 >= x1 || y0 >= y1) return;
    for (yy = (int)y0; yy < (int)y1; yy++) {
        uint32_t *row = win->pixels + (size_t)yy * (size_t)win->w;
        long long xx;
        for (xx = x0; xx < x1; xx++) row[xx] = pack_color(color);
    }
}

void clear(BxGfxWindow *win, int color)
{
    size_t i, n;
    uint32_t v;
    if (!win) return;
    v = pack_color(color);
    n = (size_t)win->w * (size_t)win->h;
    for (i = 0; i < n; i++) win->pixels[i] = v;
}

void present(BxGfxWindow *win)
{
    SDL_Surface *ws;
    if (!win) return;
    ws = SDL_GetWindowSurface(win->sdl_window);
    if (!ws) return;
    SDL_BlitSurface(win->surface, NULL, ws, NULL);
    SDL_UpdateWindowSurface(win->sdl_window);
}

int get_pixel(BxGfxWindow *win, int x, int y)
{
    if (!win) return -1;
    if (x < 0 || y < 0 || x >= win->w || y >= win->h) return -1;
    return (int)(win->pixels[(size_t)y * (size_t)win->w + (size_t)x] & 0x00FFFFFFu);
}

/* Translate one SDL_Event into the flat (kind, a, b) form.  Returns 1 when the
 * event is represented by the shim's event set, 0 to ignore it. */
static int classify_event(const SDL_Event *ev, Uint32 *wid,
                          int *kind, int *a, int *b)
{
    switch (ev->type) {
    case SDL_QUIT:
        *wid = 0;
        *kind = BXGFX_EV_CLOSE;
        *a = 0;
        *b = 0;
        return 1;
    case SDL_WINDOWEVENT:
        if (ev->window.event == SDL_WINDOWEVENT_CLOSE) {
            *wid = ev->window.windowID;
            *kind = BXGFX_EV_CLOSE;
            *a = 0;
            *b = 0;
            return 1;
        }
        return 0;
    case SDL_KEYDOWN:
        if (ev->key.repeat) return 0;
        *wid = ev->key.windowID;
        *kind = BXGFX_EV_KEY_DOWN;
        *a = (int)ev->key.keysym.sym;
        *b = (int)ev->key.keysym.mod;
        return 1;
    case SDL_KEYUP:
        *wid = ev->key.windowID;
        *kind = BXGFX_EV_KEY_UP;
        *a = (int)ev->key.keysym.sym;
        *b = (int)ev->key.keysym.mod;
        return 1;
    case SDL_MOUSEMOTION:
        *wid = ev->motion.windowID;
        *kind = BXGFX_EV_MOUSE_MOVE;
        *a = ev->motion.x;
        *b = ev->motion.y;
        return 1;
    case SDL_MOUSEBUTTONDOWN:
        *wid = ev->button.windowID;
        *kind = BXGFX_EV_MOUSE_DOWN;
        *a = ev->button.x;
        *b = ev->button.y;
        return 1;
    case SDL_MOUSEBUTTONUP:
        *wid = ev->button.windowID;
        *kind = BXGFX_EV_MOUSE_UP;
        *a = ev->button.x;
        *b = ev->button.y;
        return 1;
    default:
        return 0;
    }
}

int poll_event(BxGfxWindow *win, int *kind, int *a, int *b)
{
    SDL_Event ev;
    if (kind) *kind = 0;
    if (a) *a = 0;
    if (b) *b = 0;
    if (!win) return 0;
    if (queue_pop(win, kind, a, b)) return 1;

    /* Use the primitive SDL_PollEvent is built on.  On this SDL build
     * SDL_PollEvent intermittently returned 0 for an event that was already
     * queued (the next call delivered it); PumpEvents + PeepEvents does not. */
    SDL_PumpEvents();
    while (SDL_PeepEvents(&ev, 1, SDL_GETEVENT,
                          SDL_FIRSTEVENT, SDL_LASTEVENT) > 0) {
        Uint32 wid = 0;
        int k = 0, ea = 0, eb = 0;
        BxGfxWindow *target;
        if (!classify_event(&ev, &wid, &k, &ea, &eb)) continue;
        target = wid ? find_by_id(wid) : NULL;
        if (target == NULL || target == win) {
            /* Targeted at this window, or not addressed to a known window
             * (SDL_QUIT, synthetic events with windowID 0): deliver here. */
            if (kind) *kind = k;
            if (a) *a = ea;
            if (b) *b = eb;
            return 1;
        }
        /* Address it to the other window's pending queue.  If that queue is
         * full the event is dropped (documented limit: 64 pending events). */
        queue_push(target, k, ea, eb);
    }
    return 0;
}

int inject_event(BxGfxWindow *win, int kind, int a, int b)
{
    if (!win) return 0;
    if (kind < BXGFX_EV_KEY_DOWN || kind > BXGFX_EV_CLOSE) return 0;
    return queue_push(win, kind, a, b);
}
