/* See gfx.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

/* Shows the picture: ps5/os_ps5.c, ps4/video_ps4.c, tests/host/os_host.c. */
void os_present(const uint32_t *frame);

/* Draw here, in normal memory: blending reads the pixels back, which is very
 * slow in video memory. os_present copies it to the screen. */
static uint32_t frame[GFX_W * GFX_H];

#ifdef P2F_PS4
#define OPAQUE 0x80000000u
#else
#define OPAQUE 0xff000000u
#endif

/* 0xRRGGBB as the screen wants it. */
static inline uint32_t px(uint32_t rgb)
{
#ifdef P2F_PS4
    return OPAQUE | (rgb & 0xffffff);                      /* B, G, R, A in memory */
#else
    return OPAQUE | (rgb & 0xff) << 16 | (rgb & 0xff00) | (rgb >> 16 & 0xff);
#endif
}

/* Put c over *p; a is 0 to 255. */
static inline void blend(uint32_t *p, uint32_t c, unsigned a)
{
    uint32_t d = *p, rb, g;
    if (a == 0)
        return;
    if (a >= 255) {
        *p = c;
        return;
    }
    a += a >> 7;  /* 0 to 256 */
    rb = ((c & 0xff00ff) * a + (d & 0xff00ff) * (256 - a)) >> 8 & 0xff00ff;
    g = ((c & 0xff00) * a + (d & 0xff00) * (256 - a)) >> 8 & 0xff00;
    *p = OPAQUE | rb | g;
}

static inline unsigned cover(float f)
{
    return f <= 0 ? 0 : f >= 1 ? 255 : (unsigned)(f * 255 + 0.5f);
}

/* ---- Shapes ------------------------------------------------------------- */

void gfx_clear(uint32_t rgb)
{
    gfx_rect(0, 0, GFX_W, GFX_H, rgb);
}

void gfx_rect(int x, int y, int w, int h, uint32_t rgb)
{
    uint32_t c = px(rgb);
    int i, j;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GFX_W) w = GFX_W - x;
    if (y + h > GFX_H) h = GFX_H - y;
    for (j = 0; j < h; j++) {
        uint32_t *row = frame + (size_t)(y + j) * GFX_W + x;
        for (i = 0; i < w; i++)
            row[i] = c;
    }
}

/* How much of pixel (i, j) is inside a w x h box with corners of radius r. */
static float in_round(int i, int j, int w, int h, float r)
{
    float dx = fabsf(i + 0.5f - w * 0.5f) - (w * 0.5f - r);
    float dy = fabsf(j + 0.5f - h * 0.5f) - (h * 0.5f - r);
    float d;
    if (dx > 0 && dy > 0)
        d = sqrtf(dx * dx + dy * dy) - r;
    else
        d = (dx > dy ? dx : dy) - r;
    return 0.5f - d;
}

static uint32_t *at(int x, int y)
{
    return x < 0 || y < 0 || x >= GFX_W || y >= GFX_H ? NULL : frame + (size_t)y * GFX_W + x;
}

void gfx_round(int x, int y, int w, int h, int r, uint32_t rgb)
{
    uint32_t c = px(rgb), *p;
    int i, j;
    if (w <= 0 || h <= 0)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    gfx_rect(x, y + r, w, h - 2 * r, rgb);
    gfx_rect(x + r, y, w - 2 * r, r, rgb);
    gfx_rect(x + r, y + h - r, w - 2 * r, r, rgb);
    for (j = 0; j < r; j++) {
        for (i = 0; i < r; i++) {
            unsigned a = cover(in_round(i, j, w, h, (float)r));
            if ((p = at(x + i, y + j))) blend(p, c, a);
            if ((p = at(x + w - 1 - i, y + j))) blend(p, c, a);
            if ((p = at(x + i, y + h - 1 - j))) blend(p, c, a);
            if ((p = at(x + w - 1 - i, y + h - 1 - j))) blend(p, c, a);
        }
    }
}

void gfx_frame(int x, int y, int w, int h, int r, float t, uint32_t rgb)
{
    uint32_t c = px(rgb), *p;
    int i, j;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            float in = in_round(i, j, w, h, (float)r);
            float edge = t + 1 - in;  /* fades out t px inside the border */
            if ((p = at(x + i, y + j)))
                blend(p, c, cover(in < edge ? in : edge));
        }
    }
}

void gfx_line(float x0, float y0, float x1, float y1, float w, uint32_t rgb)
{
    float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy, r = w * 0.5f;
    int xa = (int)floorf(fminf(x0, x1) - r - 1), xb = (int)ceilf(fmaxf(x0, x1) + r + 1);
    int ya = (int)floorf(fminf(y0, y1) - r - 1), yb = (int)ceilf(fmaxf(y0, y1) + r + 1);
    uint32_t c = px(rgb), *p;
    int i, j;
    for (j = ya; j <= yb; j++) {
        for (i = xa; i <= xb; i++) {
            float ax = i + 0.5f - x0, ay = j + 0.5f - y0;
            float t = len2 > 0 ? (ax * dx + ay * dy) / len2 : 0;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            ax -= t * dx;
            ay -= t * dy;
            if ((p = at(i, j)))
                blend(p, c, cover(r + 0.5f - sqrtf(ax * ax + ay * ay)));
        }
    }
}

void gfx_ring(float cx, float cy, float r, float w, uint32_t rgb)
{
    uint32_t c = px(rgb), *p;
    int i, j, e = (int)ceilf(r + w);
    for (j = (int)cy - e; j <= (int)cy + e; j++) {
        for (i = (int)cx - e; i <= (int)cx + e; i++) {
            float ax = i + 0.5f - cx, ay = j + 0.5f - cy;
            if ((p = at(i, j)))
                blend(p, c, cover(w * 0.5f + 0.5f - fabsf(sqrtf(ax * ax + ay * ay) - r)));
        }
    }
}

void gfx_image(int x, int y, int size, const uint32_t *rgb, int r)
{
    int i, j;
    uint32_t *p;
    for (j = 0; j < size; j++) {
        for (i = 0; i < size; i++) {
            int corner = (i < r || i >= size - r) && (j < r || j >= size - r);
            if ((p = at(x + i, y + j)))
                blend(p, px(rgb[j * size + i]),
                      corner ? cover(in_round(i, j, size, size, (float)r)) : 255);
        }
    }
}

/* ---- Text --------------------------------------------------------------- */

#define SUBPIXELS 4       /* glyphs are kept at this many x offsets */
#define GLYPHS    2048    /* a power of two */

typedef struct {
    uint32_t key;         /* 0: free */
    int w, h, x, y;       /* size, and place relative to the pen */
    unsigned char *a;     /* coverage; NULL for a space */
} glyph;

static stbtt_fontinfo fonts[3];
static int fonts_ready;
static glyph glyphs[GLYPHS];
static int n_glyphs;

static stbtt_fontinfo *font(int weight)
{
    int i;
    if (!fonts_ready) {
        for (i = 0; i < 3; i++)
            stbtt_InitFont(&fonts[i], gfx_font_file(i), 0);
        fonts_ready = 1;
    }
    return &fonts[weight];
}

/* Figtree has 2000 units per em; a CSS size of n px is n px per em. */
static float scale_of(const stbtt_fontinfo *f, int size)
{
    return stbtt_ScaleForMappingEmToPixels(f, (float)size);
}

static const glyph *get_glyph(int weight, int size, int index, int sub)
{
    /* index < 4096 (the font has some 400 glyphs), size < 512 */
    uint32_t key = 1u << 31 | (uint32_t)weight << 28 | (uint32_t)sub << 24 |
                   (uint32_t)size << 12 | (uint32_t)index;
    uint32_t h = key * 2654435761u >> 21;
    stbtt_fontinfo *f = font(weight);
    float s = scale_of(f, size);
    glyph *g;

    for (; (g = &glyphs[h])->key; h = (h + 1) & (GLYPHS - 1))
        if (g->key == key)
            return g;
    if (n_glyphs >= GLYPHS * 3 / 4) {   /* start over */
        int i;
        for (i = 0; i < GLYPHS; i++)
            free(glyphs[i].a);
        memset(glyphs, 0, sizeof(glyphs));
        n_glyphs = 0;
        g = &glyphs[key * 2654435761u >> 21];
    }
    g->key = key;
    g->a = stbtt_GetGlyphBitmapSubpixel(f, s, s, (float)sub / SUBPIXELS, 0, index,
                                        &g->w, &g->h, &g->x, &g->y);
    if (!g->a)
        g->w = g->h = 0;
    n_glyphs++;
    return g;
}

/* Decode one UTF-8 code point. Invalid bytes become '?'. */
static uint32_t next_cp(const char **str)
{
    const unsigned char *p = (const unsigned char *)*str;
    uint32_t cp;
    int extra, i;
    if (p[0] < 0x80) { *str += 1; return p[0]; }
    if ((p[0] & 0xE0) == 0xC0) { cp = p[0] & 0x1F; extra = 1; }
    else if ((p[0] & 0xF0) == 0xE0) { cp = p[0] & 0x0F; extra = 2; }
    else if ((p[0] & 0xF8) == 0xF0) { cp = p[0] & 0x07; extra = 3; }
    else { *str += 1; return '?'; }
    for (i = 1; i <= extra; i++) {
        if ((p[i] & 0xC0) != 0x80) { *str += i; return '?'; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *str += extra + 1;
    return cp;
}

/* Lay out the text from s to end; draw it if asked. Returns the width. */
static float run(float x, int y, int size, int weight, uint32_t rgb, const char *s,
                 const char *end, int draw)
{
    stbtt_fontinfo *f = font(weight);
    float k = scale_of(f, size), pen = x;
    int prev = 0, base = y + (int)(size * 0.95f + 0.5f);
    uint32_t c = px(rgb);

    while (s < end && *s) {
        uint32_t cp = next_cp(&s);
        int adv, lsb, g = stbtt_FindGlyphIndex(f, (int)(cp < 32 ? ' ' : cp));
        if (!g)
            g = stbtt_FindGlyphIndex(f, '?');
        if (prev)
            pen += k * stbtt_GetGlyphKernAdvance(f, prev, g);
        if (draw) {
            int whole = (int)floorf(pen), i, j;
            const glyph *b = get_glyph(weight, size, g, (int)((pen - whole) * SUBPIXELS));
            for (j = 0; j < b->h; j++) {
                int yy = base + b->y + j;
                if (yy < 0 || yy >= GFX_H)
                    continue;
                for (i = 0; i < b->w; i++) {
                    int xx = whole + b->x + i;
                    if (xx >= 0 && xx < GFX_W)
                        blend(&frame[(size_t)yy * GFX_W + xx], c, b->a[j * b->w + i]);
                }
            }
        }
        stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
        pen += k * adv;
        prev = g;
    }
    return pen - x;
}

int gfx_text_width(int size, int weight, const char *s)
{
    return (int)ceilf(run(0, 0, size, weight, 0, s, s + strlen(s), 0));
}

int gfx_text(int x, int y, int size, int weight, uint32_t rgb, const char *s, int max_w)
{
    const char *end = s + strlen(s), *cut, *p;
    static const char DOTS[] = "...";
    float dots, w;

    if (max_w <= 0 || gfx_text_width(size, weight, s) <= max_w)
        return (int)ceilf(run((float)x, y, size, weight, rgb, s, end, 1));
    dots = run(0, 0, size, weight, 0, DOTS, DOTS + 3, 0);
    for (p = cut = s; *p; cut = p) {
        next_cp(&p);
        if (run(0, 0, size, weight, 0, s, p, 0) + dots > max_w)
            break;
    }
    while (cut > s && cut[-1] == ' ')
        cut--;
    w = run((float)x, y, size, weight, rgb, s, cut, 1);
    w += run(x + w, y, size, weight, rgb, DOTS, DOTS + 3, 1);
    return (int)ceilf(w);
}

int gfx_text_right(int x, int y, int size, int weight, uint32_t rgb, const char *s, int max_w)
{
    int w = gfx_text_width(size, weight, s);
    if (max_w > 0 && w > max_w)
        w = max_w;
    return gfx_text(x - w, y, size, weight, rgb, s, max_w);
}

int gfx_text_wrap(int x, int y, int w, int size, int weight, uint32_t rgb,
                  const char *s, int max_lines, int draw)
{
    int lines = 0;
    while (*s == ' ')
        s++;
    while (*s && lines < max_lines) {
        const char *p = s, *fit = s, *space = NULL, *next;
        if (lines == max_lines - 1) {   /* all that is left */
            if (draw)
                gfx_text(x, y, size, weight, rgb, s, w);
            return lines + 1;
        }
        while (*p) {
            const char *q = p;
            uint32_t cp = next_cp(&q);
            if (cp == ' ')
                space = p;
            if (run(0, 0, size, weight, 0, s, q, 0) > w && p > s)
                break;
            fit = p = q;
        }
        next = fit;
        if (*p && space && space > s)
            next = fit = space;
        if (draw)
            run((float)x, y, size, weight, rgb, s, fit, 1);
        for (s = next; *s == ' '; s++)
            ;
        y += size * 6 / 5;
        lines++;
    }
    return lines;
}

void gfx_present(void)
{
    os_present(frame);
}
