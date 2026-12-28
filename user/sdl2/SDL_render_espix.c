/*
 * SDL's renderer on espix's drawing lists (espix_draw.h): the software renderer, with a frame's clears,
 * rectangles, straight lines and texture copies gathered into one list, which the PPA draws on an S31.
 *
 * Slanted lines, points, triangles, copies at any other angle than a quarter turn, and the blend modes the
 * list has not got stay with the software renderer, on the same pixels and in their place in the frame.
 */
#include "SDL_internal.h"

#include "SDL_hints.h"
#include "SDL_espix.h"
#include "render/SDL_sysrender.h"

#include "espix_draw.h"
#include "espix_gfx.h"

#define LIST 128

typedef struct
{
    /* The software renderer's own, which these wrap. */
    int  (*create)(SDL_Renderer *renderer, SDL_Texture *texture);
    void (*destroy)(SDL_Renderer *renderer, SDL_Texture *texture);
    int  (*run)(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize);

    espix_pic_t         *to;        /* what the list below is for */
    espix_draw_t         list[LIST];
    int                  n;
} ESPIX_RenderData;

/* One renderer has one of these; SDL's struct has no room beside the software renderer's. */
typedef struct ESPIX_RenderNode
{
    SDL_Renderer            *renderer;
    struct ESPIX_RenderNode *next;
    ESPIX_RenderData         data;
} ESPIX_RenderNode;

static ESPIX_RenderNode *nodes;

static ESPIX_RenderData *DataOf(const SDL_Renderer *renderer)
{
    for (ESPIX_RenderNode *n = nodes; n != NULL; n = n->next) {
        if (n->renderer == renderer) {
            return &n->data;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Textures: an SDL surface over an espix one                          */
/* ------------------------------------------------------------------ */

typedef struct
{
    espix_pic_t          pic;
    espix_gfx_surface_t *surface;
    SDL_bool             nearest;   /* asked for, and not only SDL's default: then the PPA may scale it, smoothly */
} ESPIX_TextureData;

static ESPIX_TextureData *TextureOf(const SDL_Texture *texture)
{
    const SDL_Surface *s = (const SDL_Surface *)texture->driverdata;

    return (s != NULL) ? (ESPIX_TextureData *)s->userdata : NULL;
}

static int ESPIX_CreateTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    const ESPIX_RenderData *d = DataOf(renderer);
    const int               fmt = (texture->format == SDL_PIXELFORMAT_RGB565)     ? ESPIX_FMT_RGB565
                                : (texture->format == SDL_PIXELFORMAT_ARGB8888)   ? ESPIX_FMT_ARGB8888
                                : (texture->format == SDL_PIXELFORMAT_RGB888)     ? ESPIX_FMT_XRGB8888 : -1;
    ESPIX_TextureData      *t = (fmt >= 0) ? (ESPIX_TextureData *)SDL_calloc(1, sizeof(*t)) : NULL;

    if (t != NULL && (t->surface = espix_gfx_surface_new_fmt(texture->w, texture->h, (espix_fmt_t)fmt)) != NULL) {
        const int    bytes = SDL_BYTESPERPIXEL(texture->format);
        SDL_Surface *s;

        t->pic = espix_gfx_surface_pic(t->surface);
        s = SDL_CreateRGBSurfaceWithFormatFrom(t->pic.px, t->pic.w, t->pic.h, bytes * 8, t->pic.stride * bytes, texture->format);
        if (s != NULL) {
            const char *quality = SDL_GetHint(SDL_HINT_RENDER_SCALE_QUALITY);

            t->nearest = (quality != NULL && (SDL_strcmp(quality, "0") == 0 || SDL_strcasecmp(quality, "nearest") == 0)) ? SDL_TRUE : SDL_FALSE;
            s->userdata = t;
            SDL_SetSurfaceColorMod(s, texture->color.r, texture->color.g, texture->color.b);
            SDL_SetSurfaceAlphaMod(s, texture->color.a);
            SDL_SetSurfaceBlendMode(s, texture->blendMode);
            texture->driverdata = s;
            return 0;
        }
        espix_gfx_surface_free(t->surface);
    }
    SDL_free(t);
    return d->create(renderer, texture);
}

static void ESPIX_SetTextureScaleMode(SDL_Renderer *renderer, SDL_Texture *texture, SDL_ScaleMode mode)
{
    ESPIX_TextureData *t = TextureOf(texture);

    (void)renderer;
    if (t != NULL) {
        t->nearest = (mode == SDL_ScaleModeNearest) ? SDL_TRUE : SDL_FALSE;
    }
}

static void ESPIX_DestroyTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    ESPIX_TextureData *t = TextureOf(texture);

    DataOf(renderer)->destroy(renderer, texture);
    if (t != NULL) {
        espix_gfx_surface_free(t->surface);
        SDL_free(t);
    }
}

/* ------------------------------------------------------------------ */
/* A frame                                                             */
/* ------------------------------------------------------------------ */

static void Flush(ESPIX_RenderData *d)
{
    if (d->n > 0) {
        (void)espix_draw(d->to, d->list, d->n);
        d->n = 0;
    }
}

static void Add(ESPIX_RenderData *d, const espix_draw_t *job)
{
    if (d->n == LIST) {
        Flush(d);
    }
    d->list[d->n++] = *job;
}

static Uint32 ColorOf(const SDL_RenderCommand *cmd)
{
    return (Uint32)cmd->data.draw.a << 24 | (Uint32)cmd->data.draw.r << 16 | (Uint32)cmd->data.draw.g << 8 | cmd->data.draw.b;
}

/* A texture copy the list can do, turned as told: cut in the source as in the target. */
static SDL_bool AddCopy(ESPIX_RenderData *d, const SDL_RenderCommand *cmd, const SDL_Rect *src, SDL_Rect dst, int turn, const SDL_Rect *clip)
{
    ESPIX_TextureData  *t = TextureOf(cmd->data.draw.texture);
    const SDL_BlendMode mode = cmd->data.draw.blend;
    const SDL_bool      whole = (turn != 0 || src->w != dst.w || src->h != dst.h) ? SDL_TRUE : SDL_FALSE;
    SDL_Rect            in;

    if (t == NULL || &t->pic == d->to || (cmd->data.draw.r & cmd->data.draw.g & cmd->data.draw.b) != 255
        || (mode != SDL_BLENDMODE_NONE && mode != SDL_BLENDMODE_BLEND)) {
        return SDL_FALSE;
    }
    if (!SDL_IntersectRect(&dst, clip, &in)) {
        return SDL_TRUE;
    }
    if (whole && (in.w != dst.w || in.h != dst.h)) {
        return SDL_FALSE;
    }
    const espix_draw_t job = {
        .op    = (mode == SDL_BLENDMODE_BLEND) ? ESPIX_DRAW_BLEND : ESPIX_DRAW_COPY,
        .alpha = (mode == SDL_BLENDMODE_BLEND) ? cmd->data.draw.a : 255,
        .flags = (Uint8)(turn | (t->nearest ? ESPIX_DRAW_NEAREST : 0)),
        .src   = &t->pic,
        .to    = { in.x, in.y, in.w, in.h },
        .from  = { src->x + in.x - dst.x, src->y + in.y - dst.y, whole ? src->w : in.w, whole ? src->h : in.h },
    };
    Add(d, &job);
    return SDL_TRUE;
}

/* SDL_render_sw.c's, which keeps it to itself. */
typedef struct
{
    SDL_Rect         srcrect;
    SDL_Rect         dstrect;
    double           angle;
    SDL_FPoint       center;
    SDL_RendererFlip flip;
    float            scale_x;
    float            scale_y;
} CopyExData;

/* A copy flipped, and turned by quarters about its center: SDL flips first and turns with the clock. */
static SDL_bool AddTurned(ESPIX_RenderData *d, const SDL_RenderCommand *cmd, const CopyExData *c, const SDL_Point *at, const SDL_Rect *clip)
{
    const int      quarters = (int)(c->angle / 90.0) & 3;
    const SDL_Rect r = { c->dstrect.x + at->x, c->dstrect.y + at->y, c->dstrect.w, c->dstrect.h };
    const float    cx = r.x + c->center.x, cy = r.y + c->center.y;
    const SDL_bool flip_x = (c->flip & SDL_FLIP_HORIZONTAL) ? SDL_TRUE : SDL_FALSE, flip_y = (c->flip & SDL_FLIP_VERTICAL) ? SDL_TRUE : SDL_FALSE;
    SDL_Rect       to = r;
    int            turn;

    if (c->angle != 90.0 * (int)(c->angle / 90.0) || c->scale_x != 1.0f || c->scale_y != 1.0f) {
        return SDL_FALSE;
    }
    switch (quarters) {
    case 0:
        turn = 0;
        break;
    case 1:
        turn = ESPIX_DRAW_TURN_90;
        to = (SDL_Rect){ (int)(cx - (r.y + r.h - cy)), (int)(cy + (r.x - cx)), r.h, r.w };
        break;
    case 2:
        turn = ESPIX_DRAW_TURN_180;
        to = (SDL_Rect){ (int)(2 * cx) - r.x - r.w, (int)(2 * cy) - r.y - r.h, r.w, r.h };
        break;
    default:
        turn = ESPIX_DRAW_TURN_270;
        to = (SDL_Rect){ (int)(cx + (r.y - cy)), (int)(cy - (r.x + r.w - cx)), r.h, r.w };
        break;
    }
    /* A flip before a quarter turn is one of the other side after it. */
    if (flip_x) {
        turn ^= (quarters & 1) ? ESPIX_DRAW_FLIP_Y : ESPIX_DRAW_FLIP_X;
    }
    if (flip_y) {
        turn ^= (quarters & 1) ? ESPIX_DRAW_FLIP_X : ESPIX_DRAW_FLIP_Y;
    }
    return AddCopy(d, cmd, &c->srcrect, to, turn, clip);
}

static SDL_bool AddFills(ESPIX_RenderData *d, const SDL_RenderCommand *cmd, const SDL_Rect *rects, const SDL_Point *at, const SDL_Rect *clip)
{
    const SDL_BlendMode mode = cmd->data.draw.blend;

    if (mode != SDL_BLENDMODE_NONE && mode != SDL_BLENDMODE_BLEND) {
        return SDL_FALSE;
    }
    for (size_t i = 0; i < cmd->data.draw.count; i++) {
        SDL_Rect r = { rects[i].x + at->x, rects[i].y + at->y, rects[i].w, rects[i].h };
        if (SDL_IntersectRect(&r, clip, &r)) {
            const espix_draw_t job = {
                .op = ESPIX_DRAW_FILL, .alpha = 255, .to = { r.x, r.y, r.w, r.h },
                .color = ColorOf(cmd) | ((mode == SDL_BLENDMODE_NONE) ? 0xFF000000u : 0),
            };
            Add(d, &job);
        }
    }
    return SDL_TRUE;
}

/* Lines along the edges only, as a rectangle's outline is, in one flat colour: two of them meet in a pixel. */
static SDL_bool AddLines(ESPIX_RenderData *d, const SDL_RenderCommand *cmd, const SDL_Point *p, const SDL_Point *at, const SDL_Rect *clip)
{
    const size_t n = cmd->data.draw.count;

    if (cmd->data.draw.blend != SDL_BLENDMODE_NONE && (cmd->data.draw.blend != SDL_BLENDMODE_BLEND || cmd->data.draw.a != 255)) {
        return SDL_FALSE;
    }
    for (size_t i = 1; i < n; i++) {
        if (p[i].x != p[i - 1].x && p[i].y != p[i - 1].y) {
            return SDL_FALSE;
        }
    }
    for (size_t i = 1; i < n; i++) {
        SDL_Rect r = { SDL_min(p[i].x, p[i - 1].x) + at->x, SDL_min(p[i].y, p[i - 1].y) + at->y,
                       SDL_abs(p[i].x - p[i - 1].x) + 1, SDL_abs(p[i].y - p[i - 1].y) + 1 };
        if (SDL_IntersectRect(&r, clip, &r)) {
            const espix_draw_t job = { .op = ESPIX_DRAW_FILL, .alpha = 255, .to = { r.x, r.y, r.w, r.h }, .color = ColorOf(cmd) | 0xFF000000u };
            Add(d, &job);
        }
    }
    return SDL_TRUE;
}

/* What the list has not got, by the software renderer: this one command, with the state it stands in. */
static int RunOne(SDL_Renderer *renderer, const ESPIX_RenderData *d, SDL_RenderCommand *cmd, const SDL_RenderCommand *viewport,
                  const SDL_RenderCommand *cliprect, void *vertices, size_t vertsize)
{
    SDL_RenderCommand  state[2], *const next = cmd->next, *first = cmd;
    int                r;

    if (cliprect != NULL) {
        state[1] = *cliprect;
        state[1].next = first;
        first = &state[1];
    }
    if (viewport != NULL) {
        state[0] = *viewport;
        state[0].next = first;
        first = &state[0];
    }
    cmd->next = NULL;
    r = d->run(renderer, first, vertices, vertsize);
    cmd->next = next;
    return r;
}

static int ESPIX_RunCommandQueue(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    ESPIX_RenderData        *d = DataOf(renderer);
    const SDL_RenderCommand *viewport = NULL, *cliprect = NULL;
    int                      w, h, r = 0;
    ESPIX_TextureData       *target = (renderer->target != NULL) ? TextureOf(renderer->target) : NULL;
    espix_pic_t              window;

    d->to = (target != NULL) ? &target->pic : (renderer->target == NULL && ESPIX_WindowPic(renderer->window, &window)) ? &window : NULL;
    if (d->to == NULL) {
        return d->run(renderer, cmd, vertices, vertsize);
    }
    w = d->to->w, h = d->to->h;
    for (; cmd != NULL && r == 0; cmd = cmd->next) {
        const SDL_Rect  all = { 0, 0, w, h };
        const SDL_Rect *view = (viewport != NULL) ? &viewport->data.viewport.rect : &all;
        const SDL_Point at = { view->x, view->y };
        SDL_Rect        clip = *view;
        SDL_bool        done = SDL_FALSE;

        if (cliprect != NULL && cliprect->data.cliprect.enabled) {
            const SDL_Rect c = { cliprect->data.cliprect.rect.x + at.x, cliprect->data.cliprect.rect.y + at.y,
                                 cliprect->data.cliprect.rect.w, cliprect->data.cliprect.rect.h };
            if (!SDL_IntersectRect(&clip, &c, &clip)) {
                clip.w = clip.h = 0;
            }
        }
        if (!SDL_IntersectRect(&clip, &all, &clip)) {
            clip.w = clip.h = 0;
        }
        switch (cmd->command) {
        case SDL_RENDERCMD_NO_OP:
        case SDL_RENDERCMD_SETDRAWCOLOR:
            done = SDL_TRUE;
            break;
        case SDL_RENDERCMD_SETVIEWPORT:
            viewport = cmd;
            done = SDL_TRUE;
            break;
        case SDL_RENDERCMD_SETCLIPRECT:
            cliprect = cmd;
            done = SDL_TRUE;
            break;
        case SDL_RENDERCMD_CLEAR: {
            const espix_draw_t job = {
                .op = ESPIX_DRAW_FILL, .alpha = 255, .to = { 0, 0, w, h },
                .color = 0xFF000000u | (Uint32)cmd->data.color.r << 16 | (Uint32)cmd->data.color.g << 8 | cmd->data.color.b,
            };
            /* A texture may be cleared to nothing, which a fill cannot say. */
            if (cmd->data.color.a == 255 || renderer->target == NULL) {
                Add(d, &job);
                done = SDL_TRUE;
            }
            break;
        }
        case SDL_RENDERCMD_FILL_RECTS:
            done = AddFills(d, cmd, (const SDL_Rect *)((Uint8 *)vertices + cmd->data.draw.first), &at, &clip);
            break;
        case SDL_RENDERCMD_COPY: {
            const SDL_Rect *rects = (const SDL_Rect *)((Uint8 *)vertices + cmd->data.draw.first);
            const SDL_Rect  dst = { rects[1].x + at.x, rects[1].y + at.y, rects[1].w, rects[1].h };
            done = AddCopy(d, cmd, &rects[0], dst, 0, &clip);
            break;
        }
        case SDL_RENDERCMD_COPY_EX:
            done = AddTurned(d, cmd, (const CopyExData *)((Uint8 *)vertices + cmd->data.draw.first), &at, &clip);
            break;
        case SDL_RENDERCMD_DRAW_LINES:
            done = AddLines(d, cmd, (const SDL_Point *)((Uint8 *)vertices + cmd->data.draw.first), &at, &clip);
            break;
        default:
            break;
        }
        if (!done) {
            Flush(d);
            r = RunOne(renderer, d, cmd, viewport, cliprect, vertices, vertsize);
        }
    }
    Flush(d);
    return r;
}

/* ------------------------------------------------------------------ */

static void (*sw_destroy)(SDL_Renderer *renderer);

static void ESPIX_DestroyRenderer(SDL_Renderer *renderer)
{
    for (ESPIX_RenderNode **pp = &nodes; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->renderer == renderer) {
            ESPIX_RenderNode *gone = *pp;
            *pp = gone->next;
            SDL_free(gone);
            break;
        }
    }
    sw_destroy(renderer);
}

static int ESPIX_CreateRenderer(SDL_Renderer *renderer, SDL_Window *window, Uint32 flags)
{
    ESPIX_RenderNode *n = (ESPIX_RenderNode *)SDL_calloc(1, sizeof(*n));

    if (n == NULL) {
        return SDL_OutOfMemory();
    }
    if (SW_RenderDriver.CreateRenderer(renderer, window, flags) != 0) {
        SDL_free(n);
        return -1;
    }
    n->renderer = renderer;
    n->data.create = renderer->CreateTexture;
    n->data.destroy = renderer->DestroyTexture;
    n->data.run = renderer->RunCommandQueue;
    n->next = nodes;
    nodes = n;
    sw_destroy = renderer->DestroyRenderer;
    renderer->CreateTexture = ESPIX_CreateTexture;
    renderer->DestroyTexture = ESPIX_DestroyTexture;
    renderer->SetTextureScaleMode = ESPIX_SetTextureScaleMode;
    renderer->RunCommandQueue = ESPIX_RunCommandQueue;
    renderer->DestroyRenderer = ESPIX_DestroyRenderer;
    renderer->always_batch = SDL_TRUE;     /* a list is the point */
    renderer->info.name = "espix";
    renderer->info.flags |= SDL_RENDERER_ACCELERATED;
    renderer->info.flags &= ~(Uint32)SDL_RENDERER_SOFTWARE;
    return 0;
}

/* An app that asks for either kind gets this one; SDL_RENDER_DRIVER=software names SDL's own. */
SDL_RenderDriver ESPIX_RenderDriver = {
    ESPIX_CreateRenderer,
    { "espix",
      SDL_RENDERER_SOFTWARE | SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_TARGETTEXTURE,
      3,
      { SDL_PIXELFORMAT_ARGB8888, SDL_PIXELFORMAT_RGB565, SDL_PIXELFORMAT_RGB888 },
      0,
      0 }
};
