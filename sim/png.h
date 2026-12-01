// Scriitor PNG minimal pentru framebufferele de 1 bit (zlib pentru DEFLATE și CRC).
#pragma once

#include "gfx.h"

// Tonuri de gri, 1 bit pe pixel: formatul panoului (bitul 1 = alb, MSB primul)
// e chiar al PNG-ului, deci rândurile se scriu cum sunt.
int png_write(const gfx_t *g, const char *path);

// Gri pe 2 biți din cele două planuri ale epd_gray_refresh: valoarea pixelului
// e (hi << 1) | lo, adică 0, 85, 170, 255 în PNG.
int png_write_gray2(const gfx_t *hi, const gfx_t *lo, const char *path);
