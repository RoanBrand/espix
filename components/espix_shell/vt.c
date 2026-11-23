/*
 * libvterm set up the one way both of espix's terminals want it. See espix_vt.h.
 */

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "espix_vt.h"

/* xterm's sixteen, as GNOME Terminal's Tango. */
static const uint32_t s_palette[16] = {
    0x2E3436, 0xCC0000, 0x4E9A06, 0xC4A000, 0x3465A4, 0x75507B, 0x06989A, 0xD3D7CF,
    0x555753, 0xEF2929, 0x8AE234, 0xFCE94F, 0x729FCF, 0xAD7FA8, 0x34E2E2, 0xEEEEEC,
};

static void *vt_alloc(size_t size, void *data)
{
    (void)data;
    void *p = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (p == NULL) {
        p = heap_caps_calloc(1, size, MALLOC_CAP_8BIT);
    }
    if (p == NULL) {
        abort();                /* libvterm never checks */
    }
    return p;
}

static void vt_free(void *p, void *data)
{
    (void)data;
    heap_caps_free(p);
}

static const VTermAllocatorFunctions s_alloc = { .malloc = vt_alloc, .free = vt_free };

static uint16_t pack565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint16_t hex565(uint32_t rgb)
{
    return pack565((uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb);
}

uint16_t espix_vt_rgb565(const espix_vt_t *v, VTermColor c)
{
    if (VTERM_COLOR_IS_DEFAULT_FG(&c)) {
        return v->fg;
    }
    if (VTERM_COLOR_IS_DEFAULT_BG(&c)) {
        return v->bg;
    }
    if (VTERM_COLOR_IS_INDEXED(&c)) {
        return v->pal[c.indexed.idx];
    }
    return pack565(c.rgb.red, c.rgb.green, c.rgb.blue);
}

bool espix_vt_init(espix_vt_t *v, int rows, int cols, bool altscreen,
                   const VTermScreenCallbacks *cbs, void *user,
                   void (*out)(const char *s, size_t len, void *user))
{
    *v = (espix_vt_t){ 0 };
    v->vt = vterm_build(&(const struct VTermBuilder){
        .rows = rows, .cols = cols, .allocator = &s_alloc, .outbuffer_len = 64 });
    if (v->vt == NULL) {
        return false;
    }
    vterm_set_utf8(v->vt, 1);
    vterm_output_set_callback(v->vt, out, user);

    VTermState *st = vterm_obtain_state(v->vt);
    for (int i = 0; i < 16; i++) {
        VTermColor c;
        vterm_color_rgb(&c, (uint8_t)(s_palette[i] >> 16), (uint8_t)(s_palette[i] >> 8), (uint8_t)s_palette[i]);
        vterm_state_set_palette_color(st, i, &c);
    }
    vterm_state_set_bold_highbright(st, 1);

    v->vs = vterm_obtain_screen(v->vt);
    VTermColor fg, bg;
    vterm_color_rgb(&fg, (uint8_t)(ESPIX_VT_FG >> 16), (uint8_t)(ESPIX_VT_FG >> 8), (uint8_t)ESPIX_VT_FG);
    vterm_color_rgb(&bg, (uint8_t)(ESPIX_VT_BG >> 16), (uint8_t)(ESPIX_VT_BG >> 8), (uint8_t)ESPIX_VT_BG);
    vterm_screen_set_default_colors(v->vs, &fg, &bg);
    vterm_screen_enable_altscreen(v->vs, altscreen ? 1 : 0);
    /* A width change rewraps lines: shrinking moves text down a row, not off the edge. */
    vterm_screen_enable_reflow(v->vs, true);
    vterm_screen_set_damage_merge(v->vs, VTERM_DAMAGE_SCROLL);
    vterm_screen_set_callbacks(v->vs, cbs, user);
    vterm_screen_reset(v->vs, 1);

    /* Every indexed colour resolved once, as libvterm would resolve it per cell. */
    for (int i = 0; i < 256; i++) {
        VTermColor c;
        vterm_state_get_palette_color(st, i, &c);
        vterm_screen_convert_color_to_rgb(v->vs, &c);
        v->pal[i] = pack565(c.rgb.red, c.rgb.green, c.rgb.blue);
    }
    v->fg = hex565(ESPIX_VT_FG);
    v->bg = hex565(ESPIX_VT_BG);
    return true;
}

void espix_vt_free(espix_vt_t *v)
{
    if (v->vt != NULL) {
        vterm_free(v->vt);
    }
    v->vt = NULL;
    v->vs = NULL;
}

void espix_vt_cell(const espix_vt_t *v, int row, int col, espix_vt_cell_t *out)
{
    VTermScreenCell s;

    if (v->vs == NULL || !vterm_screen_get_cell(v->vs, (VTermPos){ row, col }, &s)) {
        *out = (espix_vt_cell_t){ ' ', v->fg, v->bg, ESPIX_VT_DEFAULT_BG, 1 };
        return;
    }
    VTermColor fg = s.fg, bg = s.bg;
    bool       def_bg = VTERM_COLOR_IS_DEFAULT_BG(&s.bg);
    if (s.attrs.reverse) {
        const VTermColor t = fg;
        fg     = bg;
        bg     = t;
        def_bg = false;
    }
    *out = (espix_vt_cell_t){
        .ch    = (s.chars[0] != 0 && !s.attrs.conceal) ? s.chars[0] : ' ',
        .fg    = espix_vt_rgb565(v, fg),
        .bg    = espix_vt_rgb565(v, bg),
        .attr  = (uint8_t)((s.attrs.bold ? ESPIX_VT_BOLD : 0) | (s.attrs.underline ? ESPIX_VT_UNDERLINE : 0)
                           | (def_bg ? ESPIX_VT_DEFAULT_BG : 0)),
        .width = (uint8_t)(s.width > 0 ? s.width : 1),
    };
}

/* ------------------------------------------------------------------ */
/* Keys                                                                */
/* ------------------------------------------------------------------ */

bool espix_vt_modifier(espix_vt_t *v, uint32_t keysym, bool down)
{
    switch (keysym) {
    case 0xFFE1: case 0xFFE2: v->shift = down; return true;
    case 0xFFE3: case 0xFFE4: v->ctrl  = down; return true;
    case 0xFFE7: case 0xFFE8:
    case 0xFFE9: case 0xFFEA: v->alt   = down; return true;
    default: return false;
    }
}

static VTermKey vt_key(uint32_t ks)
{
    switch (ks) {
    case 0xFF0D: return VTERM_KEY_ENTER;
    case 0xFF8D: return VTERM_KEY_KP_ENTER;
    case 0xFF09:
    case 0xFE20: return VTERM_KEY_TAB;
    case 0xFF08: return VTERM_KEY_BACKSPACE;
    case 0xFF1B: return VTERM_KEY_ESCAPE;
    case 0xFF52: return VTERM_KEY_UP;
    case 0xFF54: return VTERM_KEY_DOWN;
    case 0xFF51: return VTERM_KEY_LEFT;
    case 0xFF53: return VTERM_KEY_RIGHT;
    case 0xFF63: return VTERM_KEY_INS;
    case 0xFFFF:
    case 0xFF9F: return VTERM_KEY_DEL;
    case 0xFF50: return VTERM_KEY_HOME;
    case 0xFF57: return VTERM_KEY_END;
    case 0xFF55: return VTERM_KEY_PAGEUP;
    case 0xFF56: return VTERM_KEY_PAGEDOWN;
    default:
        break;
    }
    if (ks >= 0xFFBE && ks <= 0xFFC9) {
        return (VTermKey)(VTERM_KEY_FUNCTION_0 + 1 + (int)(ks - 0xFFBE));
    }
    return VTERM_KEY_NONE;
}

void espix_vt_key(espix_vt_t *v, uint32_t ks)
{
    const VTermModifier mods = (VTermModifier)((v->shift ? VTERM_MOD_SHIFT : 0) | (v->alt ? VTERM_MOD_ALT : 0)
                                               | (v->ctrl ? VTERM_MOD_CTRL : 0));
    const VTermKey k = vt_key(ks);
    uint32_t       cp = 0;

    if (v->vt == NULL) {
        return;
    }
    if ((ks >= 0x20 && ks <= 0x7E) || (ks >= 0xA0 && ks <= 0xFF)) {
        cp = ks;
    } else if (ks >= 0x1000100 && ks <= 0x110FFFF) {
        cp = ks - 0x1000000;
    }
    if (k != VTERM_KEY_NONE) {
        vterm_keyboard_key(v->vt, k, (VTermModifier)(mods | (ks == 0xFE20 ? VTERM_MOD_SHIFT : 0)));
    } else if (cp != 0) {
        /* Shift is already in the keysym a viewer sends. */
        vterm_keyboard_unichar(v->vt, cp, (VTermModifier)(mods & ~VTERM_MOD_SHIFT));
    }
}

/* ------------------------------------------------------------------ */
/* Shapes                                                              */
/* ------------------------------------------------------------------ */

/* Box drawing U+2500-257F: each line's weight up, down, left and right; 0 none, 1 light, 2 heavy, 3 double. */
#define B(u, d, l, r) (uint8_t)(((u) << 6) | ((d) << 4) | ((l) << 2) | (r))
static const uint8_t s_box[128] = {
    B(0,0,1,1), B(0,0,2,2), B(1,1,0,0), B(2,2,0,0), B(0,0,1,1), B(0,0,2,2), B(1,1,0,0), B(2,2,0,0),
    B(0,0,1,1), B(0,0,2,2), B(1,1,0,0), B(2,2,0,0), B(0,1,0,1), B(0,1,0,2), B(0,2,0,1), B(0,2,0,2),
    B(0,1,1,0), B(0,1,2,0), B(0,2,1,0), B(0,2,2,0), B(1,0,0,1), B(1,0,0,2), B(2,0,0,1), B(2,0,0,2),
    B(1,0,1,0), B(1,0,2,0), B(2,0,1,0), B(2,0,2,0), B(1,1,0,1), B(1,1,0,2), B(2,1,0,1), B(1,2,0,1),
    B(2,2,0,1), B(2,1,0,2), B(1,2,0,2), B(2,2,0,2), B(1,1,1,0), B(1,1,2,0), B(2,1,1,0), B(1,2,1,0),
    B(2,2,1,0), B(2,1,2,0), B(1,2,2,0), B(2,2,2,0), B(0,1,1,1), B(0,1,2,1), B(0,1,1,2), B(0,1,2,2),
    B(0,2,1,1), B(0,2,2,1), B(0,2,1,2), B(0,2,2,2), B(1,0,1,1), B(1,0,2,1), B(1,0,1,2), B(1,0,2,2),
    B(2,0,1,1), B(2,0,2,1), B(2,0,1,2), B(2,0,2,2), B(1,1,1,1), B(1,1,2,1), B(1,1,1,2), B(1,1,2,2),
    B(2,1,1,1), B(1,2,1,1), B(2,2,1,1), B(2,1,2,1), B(2,1,1,2), B(1,2,2,1), B(1,2,1,2), B(2,1,2,2),
    B(1,2,2,2), B(2,2,2,1), B(2,2,1,2), B(2,2,2,2), B(0,0,1,1), B(0,0,2,2), B(1,1,0,0), B(2,2,0,0),
    B(0,0,3,3), B(3,3,0,0), B(0,1,0,3), B(0,3,0,1), B(0,3,0,3), B(0,1,3,0), B(0,3,1,0), B(0,3,3,0),
    B(1,0,0,3), B(3,0,0,1), B(3,0,0,3), B(1,0,3,0), B(3,0,1,0), B(3,0,3,0), B(1,1,0,3), B(3,3,0,1),
    B(3,3,0,3), B(1,1,3,0), B(3,3,1,0), B(3,3,3,0), B(0,1,3,3), B(0,3,1,1), B(0,3,3,3), B(1,0,3,3),
    B(3,0,1,1), B(3,0,3,3), B(1,1,3,3), B(3,3,1,1), B(3,3,3,3), B(0,1,0,1), B(0,1,1,0), B(1,0,1,0),
    B(1,0,0,1), 0, 0, 0, B(0,0,1,0), B(1,0,0,0), B(0,0,0,1), B(0,1,0,0),
    B(0,0,2,0), B(2,0,0,0), B(0,0,0,2), B(0,2,0,0), B(0,0,1,2), B(1,2,0,0), B(0,0,2,1), B(2,1,0,0),
};
#undef B

bool espix_vt_shape(uint32_t cp)
{
    return (cp >= 0x2500 && cp <= 0x257F && s_box[cp - 0x2500] != 0) || (cp >= 0x2580 && cp <= 0x259F);
}

static void box(int x, int y, int cw, int ch, uint8_t spec, uint16_t c, espix_vt_fill_fn fill, void *ctx)
{
    const int cx = x + cw / 2 - 1, cy = y + ch / 2 - 1;
    const int wu = (spec >> 6) & 3, wd = (spec >> 4) & 3, wl = (spec >> 2) & 3, wr = spec & 3;

    /* Vertical halves, then horizontal: a weight is a width, double is two lines a gap apart. */
    for (int half = 0; half < 2; half++) {
        const int w = half ? wd : wu;
        const int y1 = half ? cy : y, y2 = half ? y + ch - 1 : cy + 1;
        if (w == 1) { fill(ctx, cx, y1, cx, y2, c, 255); }
        if (w == 2) { fill(ctx, cx, y1, cx + 1, y2, c, 255); }
        if (w == 3) { fill(ctx, cx - 1, y1, cx - 1, y2, c, 255);
                      fill(ctx, cx + 1, y1, cx + 1, y2, c, 255); }
    }
    for (int half = 0; half < 2; half++) {
        const int w = half ? wr : wl;
        const int x1 = half ? cx : x, x2 = half ? x + cw - 1 : cx + 1;
        if (w == 1) { fill(ctx, x1, cy, x2, cy, c, 255); }
        if (w == 2) { fill(ctx, x1, cy, x2, cy + 1, c, 255); }
        if (w == 3) { fill(ctx, x1, cy - 1, x2, cy - 1, c, 255);
                      fill(ctx, x1, cy + 1, x2, cy + 1, c, 255); }
    }
}

/* Block elements U+2580-259F: eighths, halves, quadrants and shades, filled exactly. */
static void block(int x, int y, int cw, int ch, uint32_t cp, uint16_t c, espix_vt_fill_fn fill, void *ctx)
{
    const int x2 = x + cw - 1, y2 = y + ch - 1;
    const int mx = x + cw / 2, my = y + ch / 2;

    if (cp == 0x2580) { fill(ctx, x, y, x2, my - 1, c, 255); return; }
    if (cp >= 0x2581 && cp <= 0x2588) {
        fill(ctx, x, y2 + 1 - (ch * (int)(cp - 0x2580) + 4) / 8, x2, y2, c, 255);
        return;
    }
    if (cp >= 0x2589 && cp <= 0x258F) {
        fill(ctx, x, y, x + (cw * (int)(0x2590 - cp) + 4) / 8 - 1, y2, c, 255);
        return;
    }
    if (cp == 0x2590) { fill(ctx, mx, y, x2, y2, c, 255); return; }
    if (cp >= 0x2591 && cp <= 0x2593) {
        fill(ctx, x, y, x2, y2, c, (uint8_t)(64 * (int)(cp - 0x2590)));
        return;
    }
    if (cp == 0x2594) { fill(ctx, x, y, x2, y + ch / 8 - 1, c, 255); return; }
    if (cp == 0x2595) { fill(ctx, x2 - cw / 8 + 1, y, x2, y2, c, 255); return; }

    /* Quadrants: upper-left, upper-right, lower-left, lower-right bits. */
    static const uint8_t q[] = { 0x4, 0x8, 0x1, 0xD, 0x9, 0x7, 0xB, 0x2, 0x6, 0xE };
    const uint8_t m = q[cp - 0x2596];
    if (m & 1) { fill(ctx, x, y, mx - 1, my - 1, c, 255); }
    if (m & 2) { fill(ctx, mx, y, x2, my - 1, c, 255); }
    if (m & 4) { fill(ctx, x, my, mx - 1, y2, c, 255); }
    if (m & 8) { fill(ctx, mx, my, x2, y2, c, 255); }
}

void espix_vt_draw_shape(uint32_t cp, int x, int y, int cw, int ch, uint16_t c,
                         espix_vt_fill_fn fill, void *ctx)
{
    if (cp >= 0x2500 && cp <= 0x257F && s_box[cp - 0x2500] != 0) {
        box(x, y, cw, ch, s_box[cp - 0x2500], c, fill, ctx);
    } else if (cp >= 0x2580 && cp <= 0x259F) {
        block(x, y, cw, ch, cp, c, fill, ctx);
    }
}
