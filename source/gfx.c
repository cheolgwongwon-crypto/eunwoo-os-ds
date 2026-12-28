/*
 * gfx.c - EUNWOO-OS DS portable software renderer
 */
#include "gfx.h"
#include "font.h"

static int clamp5(int v) { return v < 0 ? 0 : (v > 31 ? 31 : v); }

uint16_t gfx_mix(uint16_t a, uint16_t b, int t)
{
    int r0 = a & 31, g0 = (a >> 5) & 31, b0 = (a >> 10) & 31;
    int r1 = b & 31, g1 = (b >> 5) & 31, b1 = (b >> 10) & 31;
    int r = r0 + ((r1 - r0) * t) / 16;
    int g = g0 + ((g1 - g0) * t) / 16;
    int bl = b0 + ((b1 - b0) * t) / 16;
    return PIX15(clamp5(r), clamp5(g), clamp5(bl));
}

uint16_t gfx_shade(uint16_t c, int num, int den)
{
    int r, g, b;
    if (den == 0) den = 1;
    r = ((c & 31) * num) / den;
    g = (((c >> 5) & 31) * num) / den;
    b = (((c >> 10) & 31) * num) / den;
    return PIX15(clamp5(r), clamp5(g), clamp5(b));
}

/* ------------------------------------------------------------- primitives */

void gfx_clear(uint16_t *fb, uint16_t col)
{
    int i;
    for (i = 0; i < SCREEN_W * SCREEN_H; i++) fb[i] = col;
}

void gfx_pixel(uint16_t *fb, int x, int y, uint16_t col)
{
    if ((unsigned)x < (unsigned)SCREEN_W && (unsigned)y < (unsigned)SCREEN_H)
        fb[y * SCREEN_W + x] = col;
}

void gfx_hline(uint16_t *fb, int x0, int x1, int y, uint16_t col)
{
    int n;
    uint16_t *p;
    if ((unsigned)y >= (unsigned)SCREEN_H) return;
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (x0 < 0) x0 = 0;
    if (x1 > SCREEN_W - 1) x1 = SCREEN_W - 1;
    if (x0 > x1) return;
    p = fb + y * SCREEN_W + x0;
    n = x1 - x0 + 1;
    while (n--) *p++ = col;
}

void gfx_vline(uint16_t *fb, int x, int y0, int y1, uint16_t col)
{
    uint16_t *p;
    if ((unsigned)x >= (unsigned)SCREEN_W) return;
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (y0 < 0) y0 = 0;
    if (y1 > SCREEN_H - 1) y1 = SCREEN_H - 1;
    if (y0 > y1) return;
    p = fb + y0 * SCREEN_W + x;
    while (y0++ <= y1) { *p = col; p += SCREEN_W; }
}

void gfx_fill_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col)
{
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w - 1; if (x1 > SCREEN_W - 1) x1 = SCREEN_W - 1;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h - 1; if (y1 > SCREEN_H - 1) y1 = SCREEN_H - 1;
    int row;
    if (x0 > x1 || y0 > y1) return;
    for (row = y0; row <= y1; row++) {
        uint16_t *p = fb + row * SCREEN_W + x0;
        int n = x1 - x0 + 1;
        while (n--) *p++ = col;
    }
}

void gfx_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col)
{
    if (w <= 0 || h <= 0) return;
    gfx_hline(fb, x, x + w - 1, y, col);
    gfx_hline(fb, x, x + w - 1, y + h - 1, col);
    gfx_vline(fb, x, y, y + h - 1, col);
    gfx_vline(fb, x + w - 1, y, y + h - 1, col);
}

static int isqrt_i(int v)
{
    int s = 0;
    if (v <= 0) return 0;
    while ((s + 1) * (s + 1) <= v) s++;
    return s;
}

/* horizontal inset of a rounded rectangle row */
static int rrect_inset(int dy, int h, int r)
{
    int d = dy, a, rr, s, inset;
    if (dy >= h - r) d = h - 1 - dy;
    if (r <= 0 || d >= r) return 0;
    a = 2 * (r - d) - 1;
    rr = 4 * r * r - a * a;
    if (rr <= 0) return r;
    s = isqrt_i(rr);
    inset = r - (s + 1) / 2;
    return inset < 0 ? 0 : inset;
}

void gfx_fill_round_rect(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t col)
{
    int row;
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (row = 0; row < h; row++) {
        int in = rrect_inset(row, h, r);
        gfx_hline(fb, x + in, x + w - 1 - in, y + row, col);
    }
}

void gfx_round_rect(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t fill, uint16_t border)
{
    int row;
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (row = 0; row < h; row++) {
        int in = rrect_inset(row, h, r);
        int xl = x + in, xr = x + w - 1 - in;
        gfx_hline(fb, xl, xr, y + row, border);
        if (row > 0 && row < h - 1 && xr - xl >= 2) gfx_hline(fb, xl + 1, xr - 1, y + row, fill);
    }
}

void gfx_gradient_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t top, uint16_t bottom)
{
    int row;
    for (row = 0; row < h; row++) {
        int t = h > 1 ? (row * 16) / (h - 1) : 0;
        gfx_hline(fb, x, x + w - 1, y + row, gfx_mix(top, bottom, t));
    }
}

void gfx_round_gradient(uint16_t *fb, int x, int y, int w, int h, int r, uint16_t top, uint16_t bot, uint16_t border)
{
    int row;
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (row = 0; row < h; row++) {
        int in = rrect_inset(row, h, r);
        int xl = x + in, xr = x + w - 1 - in;
        int t = h > 1 ? (row * 16) / (h - 1) : 0;
        gfx_hline(fb, xl, xr, y + row, border);
        if (row > 0 && row < h - 1 && xr - xl >= 2)
            gfx_hline(fb, xl + 1, xr - 1, y + row, gfx_mix(top, bot, t));
    }
}

/* ------------------------------------------------------------------- text */

int gfx_text_width(const char *s, int scale)
{
    int n = gfx_strlen(s);
    if (n <= 0) return 0;
    return n * 6 * scale - scale;
}

void gfx_glyph(uint16_t *fb, int x, int y, char c, uint16_t col, int scale)
{
    int idx = (unsigned char)c - FONT_FIRST_CHAR;
    const uint8_t *g;
    int cx, cy;
    if (scale < 1) scale = 1;
    if (idx < 0 || idx > FONT_LAST_CHAR - FONT_FIRST_CHAR) return;
    if (c == ' ') return;
    g = font5x7[idx];
    for (cx = 0; cx < 5; cx++) {
        uint8_t bits = g[cx];
        if (!bits) continue;
        for (cy = 0; cy < 7; cy++) {
            if (bits & (1u << cy)) {
                int px = x + cx * scale, py = y + cy * scale;
                if (scale == 1) gfx_pixel(fb, px, py, col);
                else gfx_fill_rect(fb, px, py, scale, scale, col);
            }
        }
    }
}

void gfx_text_n(uint16_t *fb, int x, int y, const char *s, int n, uint16_t col, int scale)
{
    int i;
    if (scale < 1) scale = 1;
    for (i = 0; i < n && s[i]; i++) {
        gfx_glyph(fb, x, y, s[i], col, scale);
        x += 6 * scale;
    }
}

void gfx_text(uint16_t *fb, int x, int y, const char *s, uint16_t col, int scale)
{
    gfx_text_n(fb, x, y, s, 100000, col, scale);
}

void gfx_text_center(uint16_t *fb, int cx, int y, const char *s, uint16_t col, int scale)
{
    int w = gfx_text_width(s, scale);
    gfx_text(fb, cx - w / 2, y, s, col, scale);
}

void gfx_text_right(uint16_t *fb, int xr, int y, const char *s, uint16_t col, int scale)
{
    int w = gfx_text_width(s, scale);
    gfx_text(fb, xr - w, y, s, col, scale);
}

/* ----------------------------------------------------------- string utils */

int gfx_strlen(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    return n;
}

void gfx_strcopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void gfx_strcat(char *dst, const char *src, int cap)
{
    int n = gfx_strlen(dst), i = 0;
    while (src[i] && n < cap - 1) { dst[n++] = src[i++]; }
    dst[n] = 0;
}

void gfx_strcat_int(char *dst, int v, int cap)
{
    char tmp[12];
    int n = 0, i;
    unsigned int u;
    if (v < 0) { gfx_strcat(dst, "-", cap); u = (unsigned int)(-v); }
    else u = (unsigned int)v;
    if (u == 0) tmp[n++] = '0';
    while (u > 0 && n < 11) { tmp[n++] = (char)('0' + (u % 10)); u /= 10; }
    for (i = n - 1; i >= 0; i--) {
        char s[2];
        s[0] = tmp[i]; s[1] = 0;
        gfx_strcat(dst, s, cap);
    }
}
