/*
 * gfx.h - EUNWOO-OS DS portable software renderer (256x192, 16-bit BGR555)
 *
 * Every pixel of both DS screens is drawn into a plain RAM framebuffer
 * (uint16_t[256*192]).  Nothing here touches hardware, so the exact same
 * code is compiled into the NDS ROM and into the host preview/test tool.
 * Pixel format: bit15 set = opaque, bits 0-4 R, 5-9 G, 10-14 B.
 */
#ifndef EUNWOO_GFX_H
#define EUNWOO_GFX_H

#include <stdint.h>

#define SCREEN_W 256
#define SCREEN_H 192

#define PIX15(r, g, b) ((uint16_t)(0x8000u | ((r) & 31u) | (((g) & 31u) << 5) | (((b) & 31u) << 10)))

/* Clamp int to [lo, hi] */
static inline int gfx_clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

uint16_t gfx_mix(uint16_t a, uint16_t b, int t);
uint16_t gfx_shade(uint16_t c, int num, int den);

void gfx_clear(uint16_t *fb, uint16_t col);
void gfx_pixel(uint16_t *fb, int x, int y, uint16_t col);
void gfx_hline(uint16_t *fb, int x0, int x1, int y, uint16_t col);
void gfx_vline(uint16_t *fb, int x, int y0, int y1, uint16_t col);
void gfx_fill_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col);
void gfx_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col);
void gfx_fill_round_rect(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t col);
void gfx_round_rect(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t fill, uint16_t border);
void gfx_round_gradient(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t top, uint16_t bot, uint16_t border);
void gfx_gradient_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t top, uint16_t bottom);

/* 5x7 ASCII font, cell = 6x8 pixels at scale 1 */
int  gfx_text_width(const char *s, int scale);
void gfx_text(uint16_t *fb, int x, int y, const char *s, uint16_t col, int scale);
void gfx_text_n(uint16_t *fb, int x, int y, const char *s, int n, uint16_t col, int scale);
void gfx_text_center(uint16_t *fb, int cx, int y, const char *s, uint16_t col, int scale);
void gfx_text_right(uint16_t *fb, int xr, int y, const char *s, uint16_t col, int scale);
void gfx_glyph(uint16_t *fb, int x, int y, char c, uint16_t col, int scale);

/* tiny string helpers (no stdio needed) */
int  gfx_strlen(const char *s);
void gfx_strcopy(char *dst, const char *src, int cap);
void gfx_strcat(char *dst, const char *src, int cap);
void gfx_strcat_int(char *dst, int v, int cap);

#endif /* EUNWOO_GFX_H */
