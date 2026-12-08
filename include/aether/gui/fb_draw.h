#ifndef _AETHER_GUI_FB_DRAW_H
#define _AETHER_GUI_FB_DRAW_H

#include <stdint.h>

/// \brief Initialise drawing layer (call after fb_init).
///
/// \return No value.
void fb_draw_init(void);

uint32_t fb_draw_width(void);
uint32_t fb_draw_height(void);

void fb_draw_pixel(int x, int y, uint32_t color);
void fb_draw_rect(int x, int y, int w, int h, uint32_t color);
void fb_draw_hline(int x, int y, int w, uint32_t color);
void fb_draw_vline(int x, int y, int h, uint32_t color);

/// \brief Draw a border rectangle (outline only).
///
/// \param x X.
/// \param y Y.
/// \param w W.
/// \param h H.
/// \param color Color.
/// \return No value.
void fb_draw_border(int x, int y, int w, int h, uint32_t color);

/// \brief Draw a character (8x16 glyph) at pixel position (px, py).
///
/// \param px Px.
/// \param py Py.
/// \param c C.
/// \param fg Fg.
/// \param bg Bg.
/// \return No value.
void fb_draw_char(int px, int py, char c, uint32_t fg, uint32_t bg);

/// \brief Draw a null-terminated string. Returns end x position.
///
/// \param px Px.
/// \param py Py.
/// \param s S.
/// \param fg Fg.
/// \param bg Bg.
/// \return end x position.
int fb_draw_string(int px, int py, const char *s, uint32_t fg, uint32_t bg);

/// \brief Draw a decimal number.
///
/// \param px Px.
/// \param py Py.
/// \param n N.
/// \param fg Fg.
/// \param bg Bg.
/// \return Result of type int.
int fb_draw_dec(int px, int py, uint64_t n, uint32_t fg, uint32_t bg);

#endif
