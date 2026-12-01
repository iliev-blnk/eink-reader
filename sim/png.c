#include "png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t b[4];
    put32(b, len);
    fwrite(b, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    uLong crc = crc32(0, (const Bytef *)type, 4);
    if (len) crc = crc32(crc, data, len);    // crc32(_, NULL, _) l-ar readuce la 0
    put32(b, (uint32_t)crc);
    fwrite(b, 1, 4, f);
}

// Scrie rândurile deja filtrate (primul octet al fiecăruia e 0) cu adâncimea dată.
static int write_raw(const char *path, int width, int height, int depth, uint8_t *raw, size_t raw_len)
{
    uLongf z_len = compressBound((uLong)raw_len);
    uint8_t *z = malloc(z_len);
    if (!z) return 1;
    int st = compress2(z, &z_len, raw, (uLong)raw_len, 9);
    FILE *f = st == Z_OK ? fopen(path, "wb") : NULL;
    if (!f) { if (st == Z_OK) perror(path); free(z); return 1; }
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    uint8_t ihdr[13];
    put32(ihdr, (uint32_t)width);
    put32(ihdr + 4, (uint32_t)height);
    ihdr[8] = (uint8_t)depth, ihdr[9] = 0, ihdr[10] = 0, ihdr[11] = 0, ihdr[12] = 0;   // gri, fără întrețesere
    fwrite(sig, 1, 8, f);
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)z_len);
    chunk(f, "IEND", NULL, 0);
    free(z);
    return fclose(f) != 0;
}

int png_write(const gfx_t *g, const char *path)
{
    size_t row = (size_t)g->stride + 1, raw_len = row * (size_t)g->height;
    uint8_t *raw = malloc(raw_len);
    if (!raw) return 1;
    for (int y = 0; y < g->height; y++) {
        raw[y * row] = 0;    // filtrul: niciunul
        memcpy(raw + y * row + 1, g->buf + (size_t)y * (size_t)g->stride, (size_t)g->stride);
    }
    int err = write_raw(path, g->width, g->height, 1, raw, raw_len);
    free(raw);
    return err;
}

int png_write_gray2(const gfx_t *hi, const gfx_t *lo, const char *path)
{
    size_t bytes = ((size_t)hi->width * 2 + 7) / 8, row = bytes + 1, raw_len = row * (size_t)hi->height;
    uint8_t *raw = calloc(1, raw_len);
    if (!raw) return 1;
    for (int y = 0; y < hi->height; y++) {
        const uint8_t *h = hi->buf + (size_t)y * (size_t)hi->stride, *l = lo->buf + (size_t)y * (size_t)lo->stride;
        uint8_t *out = raw + y * row + 1;
        for (int x = 0; x < hi->width; x++) {
            int bit = 7 - x % 8, v = ((h[x / 8] >> bit) & 1) << 1 | ((l[x / 8] >> bit) & 1);
            out[x / 4] |= (uint8_t)(v << (6 - 2 * (x % 4)));
        }
    }
    int err = write_raw(path, hi->width, hi->height, 2, raw, raw_len);
    free(raw);
    return err;
}
