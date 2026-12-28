/*
 * SDL2's espix video backend: a window, or the screen, over espix_gfx.
 *
 * SDL's model is a window with a framebuffer the application draws into, and
 * events. espix's is the same: espix_gfx_open_window() is the window (or the
 * screen, where there is no desktop), an espix_gfx_surface is the framebuffer,
 * and espix_gfx_attach() makes it the window's content and says what changed.
 * The desktop composites the app's surface itself, as a Wayland compositor
 * reads a client's buffer: no copy, and no buffer of the window's. SDL draws
 * into its one framebuffer whenever it likes, so a recomposite mid-render may
 * show a torn frame, as on X11 without a compositor. The screen copies on
 * present instead, scaled to the canvas.
 *
 * What espix delivers is an X11 keysym per key and an absolute pointer (a
 * viewer) or a delta (a local mouse), so the key table below is the only
 * espix-specific knowledge in here. The wheel arrives as RFB's buttons 4 and 5
 * in the pointer's button mask, as it does on X11.
 */
#include "SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_ESPIX

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "SDL_hints.h"
#include "SDL_video.h"
#include "SDL_mouse.h"

#include "video/SDL_sysvideo.h"
#include "video/SDL_pixels_c.h"
#include "events/SDL_events_c.h"
#include "events/SDL_mouse_c.h"
#include "events/SDL_keyboard_c.h"
#include "events/SDL_windowevents_c.h"

#include "SDL_espix.h"
#include "espix_gfx.h"

#define ESPIXVID_DRIVER_NAME "espix"

/* The mode the display service starts at, and the sizes a game may ask for. */
#define ESPIX_DEFAULT_W 800
#define ESPIX_DEFAULT_H 600

typedef struct {
    espix_gfx_t         *g;      /* the window, or the screen */
    espix_gfx_surface_t *surf;   /* the framebuffer SDL draws into */
    int                  w, h;
    Uint8                buttons; /* RFB's mask, as of the last pointer event */
    SDL_bool             ctrl, alt;
} ESPIX_WindowData;

/* What SDL_WaitEvent() sleeps on beside the windows: SDL_PushEvent() from another thread. */
static int s_wake[2] = { -1, -1 };

static void ESPIX_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

static int ESPIX_VideoInit(_THIS)
{
    SDL_DisplayMode mode;

    SDL_zero(mode);
    mode.format       = SDL_PIXELFORMAT_RGB565;
    mode.w            = ESPIX_DEFAULT_W;
    mode.h            = ESPIX_DEFAULT_H;
    mode.refresh_rate = 60;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);

    /* A full-screen window may ask for one of these; the display service is the one
     * that decides, and espix_gfx_open_mode() is the claim that sets it. */
    static const struct { int w, h; } sizes[] = {
        { 320, 240 }, { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 },
    };
    for (size_t i = 0; i < SDL_arraysize(sizes); i++) {
        mode.w = sizes[i].w;
        mode.h = sizes[i].h;
        SDL_AddDisplayMode(&_this->displays[0], &mode);
    }
    if (pipe2(s_wake, O_NONBLOCK | O_CLOEXEC) != 0) {
        s_wake[0] = s_wake[1] = -1;     /* SDL looks for events every millisecond instead */
    }
    return 0;
}

static void ESPIX_VideoQuit(_THIS)
{
    (void)_this;
    for (int i = 0; i < 2; i++) {
        if (s_wake[i] >= 0) {
            close(s_wake[i]);
            s_wake[i] = -1;
        }
    }
}

static int ESPIX_GetDisplayBounds(_THIS, SDL_VideoDisplay *display, SDL_Rect *rect)
{
    (void)_this;
    rect->x = 0;
    rect->y = 0;
    rect->w = display->current_mode.w;
    rect->h = display->current_mode.h;
    return 0;
}

/* Nothing to change here: the size is the window's, claimed when it opens. */
static int ESPIX_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode)
{
    (void)_this;
    (void)display;
    (void)mode;
    return 0;
}

static int ESPIX_CreateSDLWindow(_THIS, SDL_Window *window)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)SDL_calloc(1, sizeof(*wd));

    if (wd == NULL) {
        return SDL_OutOfMemory();
    }
    /* A window first. SDL masks SDL_WINDOW_FULLSCREEN out of window->flags until
     * SDL_UpdateFullscreenMode() runs, and that is where SetWindowFullscreen() below is
     * called: fullscreen is a transition after creation, not a flag to read here. Where no
     * desktop runs, open_window() is the screen at this size already. */
    wd->g = espix_gfx_open_window(window->title, window->w, window->h, 0);
    if (wd->g == NULL) {
        SDL_free(wd);
        return SDL_SetError("espix: no display (is 'vnc start' or 'display start' running?)");
    }
    window->driverdata = wd;

    return 0;
}

/*
 * Fullscreen is the screen rather than a window: close the one and open the other. SDL
 * calls this after it has set the window's size from the display mode, and before the
 * framebuffer exists, so the surface is created at the size the screen actually took.
 */
static void ESPIX_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display,
                                      SDL_bool fullscreen)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)window->driverdata;

    (void)_this;
    (void)display;
    if (wd == NULL || wd->g == NULL) {
        return;
    }
    /* espix_gfx says which it gave us: a window under a desktop, or the screen. */
    if (fullscreen == !espix_gfx_is_window(wd->g)) {
        return;
    }
    espix_gfx_close(wd->g);
    wd->g = fullscreen
          ? espix_gfx_open_window(NULL, window->w, window->h, ESPIX_GFX_FULLSCREEN)
          : espix_gfx_open_window(window->title, window->w, window->h, 0);
    if (wd->g == NULL) {
        SDL_SetError("espix: could not switch the window to %s",
                     fullscreen ? "full screen" : "a window");
    }
}

static void ESPIX_SetWindowTitle(_THIS, SDL_Window *window)
{
    (void)_this;
    (void)window;   /* espix_gfx has no title update: the window keeps the one it opened with */
}

static void ESPIX_SetWindowIcon(_THIS, SDL_Window *window, SDL_Surface *icon)
{
    (void)_this;
    (void)window;
    (void)icon;
}

static void ESPIX_DestroyWindow(_THIS, SDL_Window *window)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)window->driverdata;

    (void)_this;
    if (wd == NULL) {
        return;
    }
    espix_gfx_surface_free(wd->surf);
    espix_gfx_close(wd->g);
    SDL_free(wd);
    window->driverdata = NULL;
}

static void ESPIX_DestroyWindowFramebuffer(_THIS, SDL_Window *window);

static int ESPIX_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format,
                                         void **pixels, int *pitch)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)window->driverdata;
    espix_gfx_fb_t    fb;

    (void)_this;
    if (wd == NULL || wd->g == NULL) {
        return SDL_SetError("espix: the window has no display handle");
    }
    ESPIX_DestroyWindowFramebuffer(_this, window);

    wd->surf = espix_gfx_surface_new(window->w, window->h);
    if (wd->surf == NULL) {
        return SDL_SetError("espix: no PSRAM for a %dx%d framebuffer", window->w, window->h);
    }
    fb = espix_gfx_surface_lock(wd->surf);
    if (fb.pixels == NULL) {
        espix_gfx_surface_free(wd->surf);
        wd->surf = NULL;
        return SDL_SetError("espix: the framebuffer did not map");
    }
    wd->w = fb.w;
    wd->h = fb.h;
    espix_gfx_surface_unlock(wd->surf);

    *format = SDL_PIXELFORMAT_RGB565;
    *pixels = fb.pixels;
    *pitch  = fb.stride * 2;
    return 0;
}

SDL_bool ESPIX_WindowPic(SDL_Window *window, espix_pic_t *pic)
{
    const ESPIX_WindowData *wd = (window != NULL) ? (const ESPIX_WindowData *)window->driverdata : NULL;

    if (wd == NULL || wd->surf == NULL) {
        return SDL_FALSE;
    }
    *pic = espix_gfx_surface_pic(wd->surf);
    return SDL_TRUE;
}

static int ESPIX_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                         const SDL_Rect *rects, int numrects)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)window->driverdata;

    (void)_this;
    if (wd == NULL || wd->surf == NULL) {
        return -1;
    }
    if (numrects <= 0) {
        espix_gfx_attach(wd->g, wd->surf, 0, 0, wd->w, wd->h);
    } else {
        for (int i = 0; i < numrects; i++) {
            if (rects[i].w > 0 && rects[i].h > 0) {
                espix_gfx_attach(wd->g, wd->surf, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
            }
        }
    }
    return 0;
}

static void ESPIX_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    ESPIX_WindowData *wd = (ESPIX_WindowData *)window->driverdata;

    (void)_this;
    if (wd != NULL && wd->surf != NULL) {
        espix_gfx_surface_free(wd->surf);
        wd->surf = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Keys: an X11 keysym, as RFB and the console both deliver             */
/* ------------------------------------------------------------------ */

static SDL_Scancode ESPIX_KeysymToScancode(Uint32 ks)
{
    if (ks >= 'a' && ks <= 'z') {
        return (SDL_Scancode)(SDL_SCANCODE_A + (ks - 'a'));
    }
    if (ks >= 'A' && ks <= 'Z') {
        return (SDL_Scancode)(SDL_SCANCODE_A + (ks - 'A'));
    }
    if (ks >= '1' && ks <= '9') {
        return (SDL_Scancode)(SDL_SCANCODE_1 + (ks - '1'));
    }
    switch (ks) {
    case '0':            return SDL_SCANCODE_0;
    case 0x20:           return SDL_SCANCODE_SPACE;
    case 0x2D: case 0x5F: return SDL_SCANCODE_MINUS;
    case 0x3D: case 0x2B: return SDL_SCANCODE_EQUALS;
    case 0x5B: case 0x7B: return SDL_SCANCODE_LEFTBRACKET;
    case 0x5D: case 0x7D: return SDL_SCANCODE_RIGHTBRACKET;
    case 0x5C: case 0x7C: return SDL_SCANCODE_BACKSLASH;
    case 0x3B: case 0x3A: return SDL_SCANCODE_SEMICOLON;
    case 0x27: case 0x22: return SDL_SCANCODE_APOSTROPHE;
    case 0x60: case 0x7E: return SDL_SCANCODE_GRAVE;
    case 0x2C: case 0x3C: return SDL_SCANCODE_COMMA;
    case 0x2E: case 0x3E: return SDL_SCANCODE_PERIOD;
    case 0x2F: case 0x3F: return SDL_SCANCODE_SLASH;
    case 0x21:           return SDL_SCANCODE_1;
    case 0x40:           return SDL_SCANCODE_2;
    case 0x23:           return SDL_SCANCODE_3;
    case 0x24:           return SDL_SCANCODE_4;
    case 0x25:           return SDL_SCANCODE_5;
    case 0x5E:           return SDL_SCANCODE_6;
    case 0x26:           return SDL_SCANCODE_7;
    case 0x2A:           return SDL_SCANCODE_8;
    case 0x28:           return SDL_SCANCODE_9;
    case 0x29:           return SDL_SCANCODE_0;
    case 0xFF08:         return SDL_SCANCODE_BACKSPACE;
    case 0xFF09: case 0xFE20: return SDL_SCANCODE_TAB;
    case 0xFF0D: case 0xFF8D: return SDL_SCANCODE_RETURN;
    case 0xFF1B:         return SDL_SCANCODE_ESCAPE;
    case 0xFF63:         return SDL_SCANCODE_INSERT;
    case 0xFFFF:         return SDL_SCANCODE_DELETE;
    case 0xFF50:         return SDL_SCANCODE_HOME;
    case 0xFF57:         return SDL_SCANCODE_END;
    case 0xFF55:         return SDL_SCANCODE_PAGEUP;
    case 0xFF56:         return SDL_SCANCODE_PAGEDOWN;
    case 0xFF51:         return SDL_SCANCODE_LEFT;
    case 0xFF52:         return SDL_SCANCODE_UP;
    case 0xFF53:         return SDL_SCANCODE_RIGHT;
    case 0xFF54:         return SDL_SCANCODE_DOWN;
    case 0xFFE1:         return SDL_SCANCODE_LSHIFT;
    case 0xFFE2:         return SDL_SCANCODE_RSHIFT;
    case 0xFFE3:         return SDL_SCANCODE_LCTRL;
    case 0xFFE4:         return SDL_SCANCODE_RCTRL;
    case 0xFFE5:         return SDL_SCANCODE_CAPSLOCK;
    case 0xFFE7:         return SDL_SCANCODE_LGUI;
    case 0xFFE8:         return SDL_SCANCODE_RGUI;
    case 0xFFE9:         return SDL_SCANCODE_LALT;
    case 0xFFEA:         return SDL_SCANCODE_RALT;
    case 0xFFEB:         return SDL_SCANCODE_LGUI;
    case 0xFFEC:         return SDL_SCANCODE_RGUI;
    case 0xFF7F:         return SDL_SCANCODE_NUMLOCKCLEAR;
    case 0xFF14:         return SDL_SCANCODE_SCROLLLOCK;
    case 0xFF13:         return SDL_SCANCODE_PAUSE;
    case 0xFF61:         return SDL_SCANCODE_PRINTSCREEN;
    case 0xFF67:         return SDL_SCANCODE_APPLICATION;
    case 0xFFAA:         return SDL_SCANCODE_KP_MULTIPLY;
    case 0xFFAB:         return SDL_SCANCODE_KP_PLUS;
    case 0xFFAC:         return SDL_SCANCODE_KP_COMMA;
    case 0xFFAD:         return SDL_SCANCODE_KP_MINUS;
    case 0xFFAE:         return SDL_SCANCODE_KP_PERIOD;
    case 0xFFAF:         return SDL_SCANCODE_KP_DIVIDE;
    case 0xFFBD:         return SDL_SCANCODE_KP_EQUALS;
    default:
        if (ks >= 0xFFB0 && ks <= 0xFFB9) {
            return (SDL_Scancode)(SDL_SCANCODE_KP_0 + (ks - 0xFFB0));
        }
        if (ks >= 0xFFBE && ks <= 0xFFC9) {
            return (SDL_Scancode)(SDL_SCANCODE_F1 + (ks - 0xFFBE));
        }
        return SDL_SCANCODE_UNKNOWN;
    }
}

/* The text a key stands for, in UTF-8; 0 for keys that type nothing. */
static int ESPIX_KeysymText(Uint32 ks, char *out)
{
    if (ks == 0xFF0D || ks == 0xFF8D) {
        out[0] = '\r';
        return 1;
    }
    if (ks == 0xFF09 || ks == 0xFE20) {
        out[0] = '\t';
        return 1;
    }
    if (ks == 0xFF08) {
        out[0] = '\b';
        return 1;
    }
    if (ks >= 0x20 && ks <= 0x7E) {
        out[0] = (char)ks;
        return 1;
    }
    if (ks >= 0xA0 && ks <= 0xFF) {
        out[0] = (char)(0xC0 | (ks >> 6));
        out[1] = (char)(0x80 | (ks & 0x3F));
        return 2;
    }
    return 0;
}

static void ESPIX_Pointer(SDL_Window *window, ESPIX_WindowData *wd, const espix_input_event_t *ev)
{
    const Uint8 was   = (Uint8)(wd->buttons & 0x07);
    const Uint8 now   = (Uint8)(ev->buttons & 0x07);
    const Uint8 wheel = (Uint8)(ev->buttons & 0x18);

    if (SDL_GetMouseFocus() != window) {
        SDL_SetMouseFocus(window);
    }
    SDL_SendMouseMotion(window, 0, 0, ev->x, ev->y);

    for (int b = 0; b < 3; b++) {
        const Uint8 bit = (Uint8)(1u << b);
        if ((was ^ now) & bit) {
            SDL_SendMouseButton(window, 0, (now & bit) ? SDL_PRESSED : SDL_RELEASED,
                                (Uint8)(b + 1));
        }
    }

    /* RFB's buttons 4 and 5 are the wheel's two directions, as on X11. */
    if (wheel & ~wd->buttons & 0x08) {
        SDL_SendMouseWheel(window, 0, 0.0f, 1.0f, SDL_MOUSEWHEEL_NORMAL);
    }
    if (wheel & ~wd->buttons & 0x10) {
        SDL_SendMouseWheel(window, 0, 0.0f, -1.0f, SDL_MOUSEWHEEL_NORMAL);
    }
    wd->buttons = ev->buttons;
}

static void ESPIX_Key(SDL_Window *window, ESPIX_WindowData *wd, const espix_input_event_t *ev)
{
    const SDL_Scancode sc = ESPIX_KeysymToScancode(ev->keysym);
    char               text[4];

    if (ev->keysym == 0xFFE3 || ev->keysym == 0xFFE4) {
        wd->ctrl = ev->down;
    } else if (ev->keysym == 0xFFE9 || ev->keysym == 0xFFEA) {
        wd->alt = ev->down;
    }

    if (SDL_GetKeyboardFocus() != window) {
        SDL_SetKeyboardFocus(window);
    }
    if (sc != SDL_SCANCODE_UNKNOWN) {
        SDL_SendKeyboardKey(ev->down ? SDL_PRESSED : SDL_RELEASED, sc);
    }

    /* No text for a chord: Ctrl+C and Alt+key are commands, not characters. */
    if (ev->down && !wd->ctrl && !wd->alt) {
        const int n = ESPIX_KeysymText(ev->keysym, text);
        if (n > 0) {
            text[n] = '\0';
            SDL_SendKeyboardText(text);
        }
    }
}

static void ESPIX_PumpEvents(_THIS)
{
    for (SDL_Window *window = _this->windows; window != NULL; window = window->next) {
        ESPIX_WindowData   *wd = (ESPIX_WindowData *)window->driverdata;
        espix_input_event_t ev;

        if (wd == NULL || wd->g == NULL) {
            continue;
        }
        while (espix_gfx_poll_event(wd->g, &ev)) {
            switch (ev.kind) {
            case ESPIX_INPUT_POINTER:
                ESPIX_Pointer(window, wd, &ev);
                break;
            case ESPIX_INPUT_MOTION:
                SDL_SendMouseMotion(window, 0, 1, ev.x, ev.y);
                break;
            case ESPIX_INPUT_KEY:
                ESPIX_Key(window, wd, &ev);
                break;
            case ESPIX_INPUT_FOCUS:
                SDL_SendWindowEvent(window, ev.x ? SDL_WINDOWEVENT_FOCUS_GAINED
                                                 : SDL_WINDOWEVENT_FOCUS_LOST, 0, 0);
                SDL_SetKeyboardFocus(ev.x ? window : NULL);
                break;
            case ESPIX_INPUT_LEAVE:
                SDL_SetMouseFocus(NULL);
                break;
            case ESPIX_INPUT_RESIZE:
                SDL_SendWindowEvent(window, SDL_WINDOWEVENT_RESIZED, ev.x, ev.y);
                break;
            case ESPIX_INPUT_CLOSE:
                SDL_SendWindowEvent(window, SDL_WINDOWEVENT_CLOSE, 0, 0);
                break;
            default:
                break;      /* FRAME: nothing in SDL2 waits for it */
            }
        }
    }
}

static void ESPIX_SendWakeupEvent(_THIS, SDL_Window *window)
{
    (void)_this;
    (void)window;
    (void)!write(s_wake[1], "", 1);
}

/* 1 when there may be something to pump, 0 at the timeout, -1 to have SDL poll instead. */
static int ESPIX_WaitEventTimeout(_THIS, int timeout)
{
    struct pollfd p[1 + 8];
    SDL_Window   *of[SDL_arraysize(p)];
    nfds_t        n = 1;

    p[0] = (struct pollfd){ .fd = s_wake[0], .events = POLLIN };
    for (SDL_Window *window = _this->windows; window != NULL; window = window->next) {
        const ESPIX_WindowData *wd = (const ESPIX_WindowData *)window->driverdata;
        if (wd == NULL || wd->g == NULL) {
            continue;
        }
        const int fd = espix_gfx_event_fd(wd->g);
        if (fd < 0 || n == SDL_arraysize(p)) {
            return -1;
        }
        of[n]  = window;
        p[n++] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    if (s_wake[0] < 0) {
        return -1;
    }
    const int r = poll(p, n, timeout);
    if (r < 0) {
        return (errno == EINTR) ? 1 : -1;   /* a signal: SDL may have made it an SDL_QUIT */
    }
    if (p[0].revents != 0) {
        char b[8];
        while (read(s_wake[0], b, sizeof(b)) > 0) {
        }
    }
    for (nfds_t i = 1; r > 0 && i < n; i++) {
        /* Another app took the whole screen: this window gets no more. */
        if ((p[i].revents & (POLLIN | POLLHUP)) == POLLHUP) {
            SDL_SendWindowEvent(of[i], SDL_WINDOWEVENT_CLOSE, 0, 0);
        }
    }
    return r > 0;
}

static int ESPIX_Available(void)
{
    const char *envr = SDL_GetHint(SDL_HINT_VIDEODRIVER);

    if (envr != NULL && SDL_strcmp(envr, ESPIXVID_DRIVER_NAME) != 0) {
        return 0;
    }
    return 1;
}

static SDL_VideoDevice *ESPIX_CreateDevice(void)
{
    SDL_VideoDevice *device;

    if (!ESPIX_Available()) {
        return NULL;
    }
    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (device == NULL) {
        SDL_OutOfMemory();
        return NULL;
    }
    device->VideoInit                = ESPIX_VideoInit;
    device->VideoQuit                = ESPIX_VideoQuit;
    device->GetDisplayBounds         = ESPIX_GetDisplayBounds;
    device->SetDisplayMode           = ESPIX_SetDisplayMode;
    device->CreateSDLWindow          = ESPIX_CreateSDLWindow;
    device->SetWindowFullscreen      = ESPIX_SetWindowFullscreen;
    device->SetWindowTitle           = ESPIX_SetWindowTitle;
    device->SetWindowIcon            = ESPIX_SetWindowIcon;
    device->DestroyWindow            = ESPIX_DestroyWindow;
    /* Its framebuffer is a surface already: SDL need not put one on a renderer, which here would be on this. */
    device->checked_texture_framebuffer = SDL_TRUE;
    device->CreateWindowFramebuffer  = ESPIX_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer  = ESPIX_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = ESPIX_DestroyWindowFramebuffer;
    device->PumpEvents               = ESPIX_PumpEvents;
    device->WaitEventTimeout         = ESPIX_WaitEventTimeout;
    device->SendWakeupEvent          = ESPIX_SendWakeupEvent;
    device->free                     = ESPIX_DeleteDevice;
    return device;
}

VideoBootStrap ESPIX_bootstrap = {
    ESPIXVID_DRIVER_NAME, "SDL espix video driver",
    ESPIX_CreateDevice,
    NULL /* no ShowMessageBox implementation */
};

#endif /* SDL_VIDEO_DRIVER_ESPIX */
