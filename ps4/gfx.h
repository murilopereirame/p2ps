/*
 * Draws on a 1920x1080 picture in memory: shapes with smooth edges, text in
 * the Figtree font, and square images. Not thread safe: only the UI thread
 * draws. The same file is in P2PS and P5F.
 */
#ifndef P2F_GFX_H
#define P2F_GFX_H

#include <stdint.h>

#define GFX_W 1920
#define GFX_H 1080

enum { GFX_MEDIUM, GFX_SEMI, GFX_BOLD };   /* font weights */

/* Colors are 0xRRGGBB. */
void gfx_clear(uint32_t rgb);
void gfx_rect(int x, int y, int w, int h, uint32_t rgb);
/* A rectangle with corners of radius r; the outline version is t px thick. */
void gfx_round(int x, int y, int w, int h, int r, uint32_t rgb);
void gfx_frame(int x, int y, int w, int h, int r, float t, uint32_t rgb);
/* A line w px thick with round ends. */
void gfx_line(float x0, float y0, float x1, float y1, float w, uint32_t rgb);
void gfx_ring(float cx, float cy, float r, float w, uint32_t rgb);
/* A picture of size x size pixels (0xRRGGBB) with corners of radius r. */
void gfx_image(int x, int y, int size, const uint32_t *rgb, int r);

/*
 * Draw one line of UTF-8 text. y is the top of the line, which is 1.2 x size
 * high. If it is wider than max_w (0: no limit) it ends in "...". Characters
 * that the font does not have (it has the Latin ones) show as '?'. Returns
 * the width.
 */
int gfx_text(int x, int y, int size, int weight, uint32_t rgb, const char *s, int max_w);
/* The same, ending at x. */
int gfx_text_right(int x, int y, int size, int weight, uint32_t rgb, const char *s, int max_w);
int gfx_text_width(int size, int weight, const char *s);
/* Break text into lines of at most w px, max_lines of them (the last one ends
 * in "..." if there is more). draw 0 only counts. Returns how many lines. */
int gfx_text_wrap(int x, int y, int w, int size, int weight, uint32_t rgb,
                  const char *s, int max_lines, int draw);

/* Show what was drawn and wait for vsync. */
void gfx_present(void);

/* fonts.c */
const unsigned char *gfx_font_file(int weight);

#endif
