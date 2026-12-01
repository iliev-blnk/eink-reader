#include "screen_bringup.h"

#include <stdio.h>

#define MARGIN 8
#define COUNTER_Y 272
#define COUNTER_H 56

static int line(gfx_t *g, int y, const char *label, const char *value)
{
    int x = gfx_text(g, &font_ui16, MARGIN, y, label, GFX_BLACK);
    gfx_text(g, &font_ui16, x + 4, y, value, GFX_BLACK);
    return y + font_ui16.line_height;
}

void screen_bringup_draw(gfx_t *g, const bringup_info_t *info)
{
    const font_t *f = &font_ui16;
    gfx_clear(g, GFX_WHITE);

    gfx_fill_rect(g, 0, 0, g->width, f->line_height + 8, GFX_BLACK);
    gfx_text(g, f, MARGIN, 4 + f->ascent, "Cititor e-ink: verificare", GFX_WHITE);

    int y = f->line_height + 8 + 6 + f->ascent;
    y = line(g, y, "Placa:", info->board);
    y = line(g, y, "Cip:", info->chip);
    y = line(g, y, "Mem.:", info->memory);
    y = line(g, y, "SD:", info->sd);
    y = line(g, y, "Baterie:", info->battery);
    y = line(g, y, "Trezire:", info->wake);

    y += 4;
    gfx_hline(g, MARGIN, y - f->ascent, g->width - 2 * MARGIN, GFX_BLACK);
    y += 8;
    gfx_text(g, f, MARGIN, y, "ăâîșț ĂÂÎȘȚ „citate”", GFX_BLACK);
    y += f->line_height;
    gfx_text(g, f, MARGIN, y, "Привет, мир! Ёё «»", GFX_BLACK);

    screen_bringup_draw_counter(g, info);

    int fy = g->height - MARGIN - 3 * f->line_height + f->ascent;
    gfx_hline(g, MARGIN, fy - f->ascent - 4, g->width - 2 * MARGIN, GFX_BLACK);
    gfx_text(g, f, MARGIN, fy, "ÎNAPOI, ÎNAINTE: parțial", GFX_BLACK);
    gfx_text(g, f, MARGIN, fy + f->line_height, "ÎNAPOI lung: niveluri de gri", GFX_BLACK);
    gfx_text(g, f, MARGIN, fy + 2 * f->line_height, "MENIU: complet · lung: somn", GFX_BLACK);
}

void screen_bringup_draw_counter(gfx_t *g, const bringup_info_t *info)
{
    const font_t *f = &font_ui16;
    char buf[64];
    gfx_fill_rect(g, MARGIN, COUNTER_Y, g->width - 2 * MARGIN, COUNTER_H, GFX_WHITE);
    gfx_rect(g, MARGIN, COUNTER_Y, g->width - 2 * MARGIN, COUNTER_H, GFX_BLACK);
    snprintf(buf, sizeof buf, "%s  ·  nr. %d", info->last_button, info->counter);
    gfx_text(g, f, MARGIN + 6, COUNTER_Y + 4 + f->ascent, buf, GFX_BLACK);
    gfx_text(g, f, MARGIN + 6, COUNTER_Y + 4 + f->ascent + f->line_height, info->last_timing, GFX_BLACK);
}

void screen_sleep_draw(gfx_t *g)
{
    const font_t *f = &font_ui16;
    gfx_clear(g, GFX_WHITE);
    const char *a = "Doarme";
    const char *b = "Apasă orice buton";
    int y = g->height / 2;
    gfx_text(g, f, (g->width - gfx_text_width(f, a)) / 2, y, a, GFX_BLACK);
    gfx_text(g, f, (g->width - gfx_text_width(f, b)) / 2, y + f->line_height, b, GFX_BLACK);
}

// ---- proba de gri ----

#define GRAY_TOP 34
#define GRAY_BAND 72

static void gray_fill(gfx_t *hi, gfx_t *lo, int x, int y, int w, int h, int level)
{
    gfx_fill_rect(hi, x, y, w, h, level & 2 ? GFX_WHITE : GFX_BLACK);
    gfx_fill_rect(lo, x, y, w, h, level & 1 ? GFX_WHITE : GFX_BLACK);
}

// Textul e alb sau negru curat, deci se scrie la fel în ambele planuri.
static void gray_text(gfx_t *hi, gfx_t *lo, int x, int y, const char *s, gfx_color_t c)
{
    gfx_text(hi, &font_ui16, x, y, s, c);
    gfx_text(lo, &font_ui16, x, y, s, c);
}

void screen_gray_draw(gfx_t *hi, gfx_t *lo, int dark_frames, int light_frames)
{
    const font_t *f = &font_ui16;
    char buf[48];
    gfx_clear(hi, GFX_WHITE);
    gfx_clear(lo, GFX_WHITE);

    gray_fill(hi, lo, 0, 0, hi->width, f->line_height + 8, 0);
    gray_text(hi, lo, MARGIN, 4 + f->ascent, "Niveluri de gri", GFX_WHITE);

    static const char *const names[4] = {"negru", "gri închis", "gri deschis", "alb"};
    for (int i = 0; i < 4; i++) {
        int level = i, y = GRAY_TOP + i * GRAY_BAND;
        gray_fill(hi, lo, MARGIN, y, hi->width - 2 * MARGIN, GRAY_BAND - 6, level);
        gfx_rect(hi, MARGIN, y, hi->width - 2 * MARGIN, GRAY_BAND - 6, GFX_BLACK);
        gfx_rect(lo, MARGIN, y, lo->width - 2 * MARGIN, GRAY_BAND - 6, GFX_BLACK);
        gfx_color_t ink = level == 0 ? GFX_WHITE : GFX_BLACK;
        gray_text(hi, lo, MARGIN + 6, y + 6 + f->ascent, names[i], ink);
        if (level == 1 || level == 2) {
            snprintf(buf, sizeof buf, "%d cadre VSL", level == 1 ? dark_frames : light_frames);
            gray_text(hi, lo, MARGIN + 6, y + 6 + f->ascent + f->line_height, buf, ink);
        }
    }

    int fy = hi->height - MARGIN - 3 * f->line_height + f->ascent;
    gfx_hline(hi, MARGIN, fy - f->ascent - 4, hi->width - 2 * MARGIN, GFX_BLACK);
    gfx_hline(lo, MARGIN, fy - f->ascent - 4, lo->width - 2 * MARGIN, GFX_BLACK);
    gray_text(hi, lo, MARGIN, fy, "ÎNAINTE +1 cadru, ÎNAPOI -1", GFX_BLACK);
    gray_text(hi, lo, MARGIN, fy + f->line_height, "scurt: închis · lung: deschis", GFX_BLACK);
    gray_text(hi, lo, MARGIN, fy + 2 * f->line_height, "MENIU: înapoi", GFX_BLACK);
}
