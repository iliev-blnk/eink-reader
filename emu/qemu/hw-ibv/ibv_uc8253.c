/*
 * Emulatorul cititorului IBV: panoul e-paper de 3,7" cu controler UC8253.
 *
 * Un model de comportament, nu de electroni: ține cele două RAM-uri de
 * imagine, fereastra parțială, alimentarea, somnul adânc și linia BUSY cu
 * timpii obișnuiți ai panoului. După fiecare reîmprospătare scrie ce s-ar
 * vedea pe ecran într-un fișier PBM.
 *
 * Forma de undă parțială e diferențială: mișcă doar pixelii la care RAM-ul
 * „vechi” diferă de cel „nou”. Dacă firmware-ul lasă „vechiul” în urmă,
 * imaginea de aici rămâne cu urme, exact ca pe panoul adevărat.
 *
 * Cu PSR REG=1 formele de undă vin din LUT-urile scrise de firmware (0x20..0x24).
 * Modelul alege LUT-ul fiecărui pixel după perechea (vechi, nou) din RAM, ca
 * în tabelul CDI, și numără cadrele nete de VSL (spre alb) minus VSH (spre
 * negru). Fiecare cadru mișcă pixelul cu o fracțiune fixă din drumul negru-alb;
 * dacă rămân nuanțe intermediare, cadrul se scrie ca PGM în loc de PBM.
 * Valoarea fracțiunii e o presupunere: arată ordinea nuanțelor, nu tonul lor.
 *
 * Ce nu se poate afla fără panou și e presupus aici: resetul software nu
 * șterge RAM-urile, dar readuce PSR, PLL și LUT-urile la valorile implicite;
 * resetul hardware și somnul adânc fac RAM-urile de nefolosit; o repetare 0
 * înseamnă tot o rulare.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "ibv.h"

#define STRIDE (IBV_EPD_WIDTH / 8)
#define FB_SIZE (STRIDE * IBV_EPD_HEIGHT)

#define CMD_PSR 0x00
#define CMD_POF 0x02
#define CMD_PON 0x04
#define CMD_DSLP 0x07
#define CMD_DTM1 0x10
#define CMD_DRF 0x12
#define CMD_DTM2 0x13
#define CMD_LUTC 0x20
#define CMD_LUTWW 0x21
#define CMD_LUTKW 0x22
#define CMD_LUTWK 0x23
#define CMD_LUTKK 0x24
#define CMD_PLL 0x30
#define CMD_CDI 0x50
#define CMD_PTL 0x90
#define CMD_PTIN 0x91
#define CMD_PTOUT 0x92
#define CMD_CCSET 0xE0
#define CMD_TSSET 0xE5
#define CMD_NONE 0x100

#define CDI_DEFAULT 0xD7
#define CDI_DDX0 0x10    /* 1 în RAM înseamnă alb */
#define PSR_REG 0x20     /* LUT-urile din registre în loc de OTP */
#define PSR_KW 0x10      /* modul alb-negru: 6 grupuri în LUT-urile pixelilor */

#define LUT_COUNT 5      /* VCOM, WW, KW, WK, KK, în ordinea comenzilor */
#define LUT_MAX 56
#define LUT_GROUP 7
#define PLL_DEFAULT 0x06
#define GRAY_STEP 13     /* din 255: ~20 de cadre de VSL duc un pixel din negru în alb */

/* Timpii BUSY, în microsecunde. */
#define T_RESET_US 1000
#define T_POWER_US 45000
#define T_FULL_US 3000000
#define T_FAST_FULL_US 1000000
#define T_PARTIAL_US 350000

#define TS_FAST_FULL 0x5A
#define TS_PARTIAL 0x6E

typedef struct IbvUc8253State {
    SSIPeripheral parent_obj;
    qemu_irq busy;
    QEMUTimer *timer;

    bool dc, rst_low, busy_low, deep_sleep, power_on, partial, ts_fix;
    bool old_valid, new_valid;
    bool refreshing, refresh_diff;
    int rx0, ry0, rx1, ry1;       /* zona reîmprospătării în curs */
    int64_t refresh_us;
    uint32_t cmd, n;              /* comanda curentă și câți octeți de date a primit */
    uint8_t cdi, ts, psr, pll;
    uint8_t lut[LUT_COUNT][LUT_MAX];
    bool lut_set[LUT_COUNT];
    bool gray;                    /* level[] ține nuanțe intermediare */
    uint8_t ptl[7];
    int wx0, wy0, wx1, wy1;       /* fereastra parțială, cu marginile incluse */

    uint8_t ram_old[FB_SIZE], ram_new[FB_SIZE];
    uint8_t shown[FB_SIZE];       /* ce e pe ecran; bitul 1 = alb */
    uint8_t level[IBV_EPD_WIDTH * IBV_EPD_HEIGHT];    /* după o trecere din registre: 0 negru, 255 alb */
    int frames;
} IbvUc8253State;

OBJECT_DECLARE_SIMPLE_TYPE(IbvUc8253State, IBV_UC8253)

static void go_busy(IbvUc8253State *s, int64_t us)
{
    s->busy_low = true;
    qemu_set_irq(s->busy, 0);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + us * 1000);
}

static void chip_reset(IbvUc8253State *s, bool hard)
{
    s->cdi = CDI_DEFAULT;
    s->psr = 0x0f;
    s->pll = PLL_DEFAULT;
    memset(s->lut_set, 0, sizeof s->lut_set);
    s->ts_fix = false;
    s->partial = false;
    s->power_on = false;
    s->wx0 = s->wy0 = 0;
    s->wx1 = IBV_EPD_WIDTH - 1;
    s->wy1 = IBV_EPD_HEIGHT - 1;
    if (hard) {
        s->cmd = CMD_NONE;
        s->deep_sleep = false;
        s->old_valid = s->new_valid = false;
    }
}

static void dump_frame(IbvUc8253State *s)
{
    g_autofree char *path = NULL;
    FILE *f;

    if (!ibv_out_dir()) {
        return;
    }
    path = g_strdup_printf("%s/%03d.%s", ibv_out_dir(), s->frames, s->gray ? "pgm" : "pbm");
    f = fopen(path, "wb");
    if (!f) {
        ibv_warn("nu pot scrie %s", path);
        return;
    }
    if (s->gray) {
        fprintf(f, "P5\n%d %d\n255\n", IBV_EPD_WIDTH, IBV_EPD_HEIGHT);
        fwrite(s->level, 1, sizeof s->level, f);
    } else {
        fprintf(f, "P4\n%d %d\n", IBV_EPD_WIDTH, IBV_EPD_HEIGHT);
        for (int i = 0; i < FB_SIZE; i++) {
            fputc(~s->shown[i] & 0xff, f);    /* în PBM 1 e negru */
        }
    }
    fclose(f);
}

/*
 * Cadrele nete spre alb ale unui LUT de pixel: VSL (10) adaugă, VSH (01)
 * scade, 0 V și VDHR nu mișcă nimic aici.
 */
static int lut_drive(const uint8_t *lut, int groups)
{
    int net = 0;

    for (int g = 0; g < groups; g++) {
        const uint8_t *p = lut + g * LUT_GROUP;
        int rep = MAX(p[0], 1), sum = 0;

        for (int ph = 0; ph < 4; ph++) {
            int ls = p[1 + ph] >> 6, n = p[1 + ph] & 0x3f;
            int sign = ls == 2 ? 1 : ls == 1 ? -1 : 0;

            sum += sign * n * MAX(p[ph < 2 ? 5 : 6], 1);
        }
        net += rep * sum;
    }
    return net;
}

/* Faza din registre: fiecare pixel își ia LUT-ul după (vechi, nou) și DDX. */
static void finish_reg_refresh(IbvUc8253State *s)
{
    int groups = s->psr & PSR_KW ? 6 : 8, drive[4];
    bool ddx0 = s->cdi & CDI_DDX0;

    /* Indexul e nou << 1 | vechi; cu DDX=01: 00 KK, 01 WK, 10 KW, 11 WW. */
    static const int ddx1[4] = {4, 3, 2, 1}, ddx0_0[4] = {1, 2, 3, 4};
    for (int k = 0; k < 4; k++) {
        int l = ddx0 ? ddx1[k] : ddx0_0[k];

        drive[k] = lut_drive(s->lut[l], l == 1 ? MIN(groups, 6) : groups);
    }
    if (!s->gray) {
        for (int i = 0; i < IBV_EPD_WIDTH * IBV_EPD_HEIGHT; i++) {
            s->level[i] = s->shown[i / 8] >> (7 - i % 8) & 1 ? 255 : 0;
        }
    }
    for (int y = s->ry0; y <= s->ry1; y++) {
        for (int x = s->rx0; x <= s->rx1; x++) {
            int i = y * STRIDE + x / 8, bit = 7 - x % 8, p = y * IBV_EPD_WIDTH + x;
            int k = (s->ram_new[i] >> bit & 1) << 1 | (s->ram_old[i] >> bit & 1);
            int v = s->level[p] + drive[k] * GRAY_STEP;

            s->level[p] = v < 0 ? 0 : v > 255 ? 255 : v;
        }
    }
    s->gray = false;
    for (int p = 0; p < IBV_EPD_WIDTH * IBV_EPD_HEIGHT; p++) {
        int i = p / 8, bit = 7 - p % 8;

        s->shown[i] = (s->shown[i] & ~(1 << bit)) | (s->level[p] >= 128) << bit;
        s->gray |= s->level[p] != 0 && s->level[p] != 255;
    }
}

static void finish_refresh(IbvUc8253State *s)
{
    uint8_t flip = s->cdi & CDI_DDX0 ? 0 : 0xff;
    bool reg = s->psr & PSR_REG;

    /* Forma de undă din OTP readuce pixelii la alb sau negru curat (modelul o face pe tot ecranul). */
    for (int y = s->ry0; !reg && y <= s->ry1; y++) {
        for (int bx = s->rx0 / 8; bx <= s->rx1 / 8; bx++) {
            int i = y * STRIDE + bx;
            uint8_t want = s->ram_new[i] ^ flip;

            if (s->refresh_diff) {
                uint8_t moved = s->ram_old[i] ^ s->ram_new[i];

                s->shown[i] = (s->shown[i] & ~moved) | (want & moved);
            } else {
                s->shown[i] = want;
            }
        }
    }
    if (reg) {
        finish_reg_refresh(s);
    } else {
        s->gray = false;
    }
    s->frames++;    /* numerotate de la 001, ca la simulator */
    dump_frame(s);
    ibv_journal("panou: cadrul %03d, %s, zona %d,%d %dx%d, %" PRId64 " ms", s->frames,
                reg ? (s->gray ? "LUT din registre, gri" : "LUT din registre")
                : s->refresh_diff ? "parțial" : s->refresh_us == T_FAST_FULL_US ? "complet rapid" : "complet",
                s->rx0, s->ry0, s->rx1 - s->rx0 + 1, s->ry1 - s->ry0 + 1, s->refresh_us / 1000);
    s->refreshing = false;
}

static void busy_done(void *opaque)
{
    IbvUc8253State *s = opaque;

    if (s->rst_low) {
        return;
    }
    if (s->refreshing) {
        finish_refresh(s);
    }
    s->busy_low = false;
    qemu_set_irq(s->busy, 1);
}

static void start_refresh(IbvUc8253State *s)
{
    if (!s->power_on) {
        ibv_warn("panou: DRF cu alimentarea oprită, nu se întâmplă nimic");
        return;
    }
    s->refresh_diff = s->ts_fix && s->ts == TS_PARTIAL;
    s->refresh_us = s->refresh_diff ? T_PARTIAL_US
                    : s->ts_fix && s->ts == TS_FAST_FULL ? T_FAST_FULL_US : T_FULL_US;
    if (s->psr & PSR_REG) {
        /* Durata e cea mai lungă dintre LUT-uri, la 5 Hz × (PLL + 1). */
        int64_t frames = 0;

        for (int l = 0; l < LUT_COUNT; l++) {
            int64_t n = 0;

            if (!s->lut_set[l]) {
                ibv_warn("panou: DRF cu LUT din registre, dar LUT-ul 0x%02x n-a fost scris", CMD_LUTC + l);
                continue;
            }
            for (int g = 0; g < (l == 1 ? 6 : 8); g++) {
                const uint8_t *p = s->lut[l] + g * LUT_GROUP;

                n += MAX(p[0], 1) * ((p[1] & 0x3f) * MAX(p[5], 1) + (p[2] & 0x3f) * MAX(p[5], 1) +
                                     (p[3] & 0x3f) * MAX(p[6], 1) + (p[4] & 0x3f) * MAX(p[6], 1));
            }
            frames = MAX(frames, n);
        }
        s->refresh_diff = false;
        s->refresh_us = frames * 1000000 / (5 * (s->pll + 1));
    }
    if (s->partial) {
        s->rx0 = s->wx0;
        s->ry0 = s->wy0;
        s->rx1 = s->wx1;
        s->ry1 = s->wy1;
    } else {
        s->rx0 = s->ry0 = 0;
        s->rx1 = IBV_EPD_WIDTH - 1;
        s->ry1 = IBV_EPD_HEIGHT - 1;
    }
    if (!s->new_valid || (s->refresh_diff && !s->old_valid)) {
        ibv_warn("panou: reîmprospătare cu RAM-ul de imagine nescris de la ultimul reset");
    }
    s->refreshing = true;
    go_busy(s, s->refresh_us);
}

/* Verifică, la următoarea comandă, că cea dinainte și-a primit toate datele. */
static void end_command(IbvUc8253State *s)
{
    if (s->cmd == CMD_DTM1 || s->cmd == CMD_DTM2) {
        uint32_t want = (s->wx1 / 8 - s->wx0 / 8 + 1) * (s->wy1 - s->wy0 + 1);
        bool whole = s->wx0 == 0 && s->wy0 == 0 && s->wx1 == IBV_EPD_WIDTH - 1 && s->wy1 == IBV_EPD_HEIGHT - 1;

        if (s->n != want) {
            ibv_warn("panou: comanda 0x%02x a primit %u octeți, fereastra are %u", s->cmd, s->n, want);
        } else if (whole) {
            *(s->cmd == CMD_DTM1 ? &s->old_valid : &s->new_valid) = true;
        }
    } else if (s->cmd >= CMD_LUTC && s->cmd <= CMD_LUTKK) {
        uint32_t want = s->cmd == CMD_LUTWW ? 42 : 56;

        if (s->n != want) {
            ibv_warn("panou: LUT-ul 0x%02x a primit %u octeți în loc de %u", s->cmd, s->n, want);
        } else {
            s->lut_set[s->cmd - CMD_LUTC] = true;
        }
    } else if (s->cmd == CMD_PLL && s->n != 1) {
        ibv_warn("panou: PLL cu %u octeți în loc de 1", s->n);
    } else if (s->cmd == CMD_PTL && s->n != 7) {
        ibv_warn("panou: PTL cu %u octeți în loc de 7", s->n);
    } else if (s->cmd == CMD_DSLP && !s->deep_sleep) {
        ibv_warn("panou: DSLP fără codul 0xA5");
    }
}

static void command(IbvUc8253State *s, uint8_t c)
{
    if (s->deep_sleep) {
        ibv_warn("panou: comanda 0x%02x în somn adânc, ignorată (trebuie un puls pe RST)", c);
        return;
    }
    end_command(s);
    if (s->busy_low) {
        ibv_warn("panou: comanda 0x%02x cu BUSY jos", c);
    }
    s->cmd = c;
    s->n = 0;

    switch (c) {
    case CMD_PON:
        s->power_on = true;
        go_busy(s, T_POWER_US);
        break;
    case CMD_POF:
        s->power_on = false;
        go_busy(s, T_POWER_US);
        break;
    case CMD_DRF:
        start_refresh(s);
        break;
    case CMD_PTIN:
        s->partial = true;
        break;
    case CMD_PTOUT:
        s->partial = false;
        s->wx0 = s->wy0 = 0;
        s->wx1 = IBV_EPD_WIDTH - 1;
        s->wy1 = IBV_EPD_HEIGHT - 1;
        break;
    case CMD_PSR:
    case CMD_DSLP:
    case CMD_DTM1:
    case CMD_DTM2:
    case CMD_CDI:
    case CMD_PTL:
    case CMD_CCSET:
    case CMD_TSSET:
    case CMD_PLL:
        break;
    case CMD_LUTC:
    case CMD_LUTWW:
    case CMD_LUTKW:
    case CMD_LUTWK:
    case CMD_LUTKK:
        s->lut_set[c - CMD_LUTC] = false;
        memset(s->lut[c - CMD_LUTC], 0, LUT_MAX);
        break;
    default:
        ibv_warn("panou: comanda 0x%02x nu e în model", c);
    }
}

static void ram_byte(IbvUc8253State *s, uint8_t *ram, uint8_t d)
{
    int bw = s->wx1 / 8 - s->wx0 / 8 + 1, rows = s->wy1 - s->wy0 + 1;

    if (s->n >= (uint32_t)(bw * rows)) {
        return;    /* prea multe date: se numără, iar end_command avertizează */
    }
    ram[(s->wy0 + s->n / bw) * STRIDE + s->wx0 / 8 + s->n % bw] = d;
}

static void data(IbvUc8253State *s, uint8_t d)
{
    if (s->deep_sleep || s->cmd == CMD_NONE) {
        return;
    }
    switch (s->cmd) {
    case CMD_PSR:
        if (s->n == 0 && !(d & 1)) {
            chip_reset(s, false);
            go_busy(s, T_RESET_US);
        } else if (s->n == 0) {
            s->psr = d;
        }
        break;
    case CMD_DSLP:
        if (s->n == 0 && d == 0xA5) {
            s->deep_sleep = true;
            s->old_valid = s->new_valid = false;
            ibv_journal("panou: somn adânc");
        }
        break;
    case CMD_DTM1:
        ram_byte(s, s->ram_old, d);
        break;
    case CMD_DTM2:
        ram_byte(s, s->ram_new, d);
        break;
    case CMD_CDI:
        if (s->n == 0) {
            s->cdi = d;
        }
        break;
    case CMD_PTL:
        if (s->n < 7) {
            s->ptl[s->n] = d;
        }
        if (s->n == 6) {
            int x0 = s->ptl[0] & 0xf8, x1 = s->ptl[1] | 7;
            int y0 = s->ptl[2] << 8 | s->ptl[3], y1 = s->ptl[4] << 8 | s->ptl[5];

            if (x0 > x1 || x1 >= IBV_EPD_WIDTH || y0 > y1 || y1 >= IBV_EPD_HEIGHT) {
                ibv_warn("panou: fereastră greșită %d..%d x %d..%d", x0, x1, y0, y1);
            } else {
                s->wx0 = x0;
                s->wx1 = x1;
                s->wy0 = y0;
                s->wy1 = y1;
            }
        }
        break;
    case CMD_CCSET:
        if (s->n == 0) {
            s->ts_fix = d & 0x02;
        }
        break;
    case CMD_TSSET:
        if (s->n == 0) {
            s->ts = d;
        }
        break;
    case CMD_PLL:
        if (s->n == 0) {
            s->pll = d;
        }
        break;
    case CMD_LUTC:
    case CMD_LUTWW:
    case CMD_LUTKW:
    case CMD_LUTWK:
    case CMD_LUTKK:
        if (s->n < LUT_MAX) {
            s->lut[s->cmd - CMD_LUTC][s->n] = d;
        }
        break;
    }
    s->n++;
}

static uint32_t uc8253_transfer(SSIPeripheral *dev, uint32_t tx)
{
    IbvUc8253State *s = IBV_UC8253(dev);

    if (!s->rst_low) {
        if (s->dc) {
            data(s, tx);
        } else {
            command(s, tx);
        }
    }
    return 0;    /* modulul n-are MISO */
}

static void dc_in(void *opaque, int n, int level)
{
    IbvUc8253State *s = opaque;

    s->dc = level;
}

static void rst_in(void *opaque, int n, int level)
{
    IbvUc8253State *s = opaque;
    bool low = !level;

    if (low == s->rst_low) {
        return;
    }
    s->rst_low = low;
    if (low) {
        if (s->refreshing) {
            ibv_warn("panou: reset în mijlocul unei reîmprospătări");
            s->refreshing = false;
        }
        ibv_journal("panou: reset hardware%s", s->deep_sleep ? ", iese din somnul adânc" : "");
        chip_reset(s, true);
        timer_del(s->timer);
        s->busy_low = true;
        qemu_set_irq(s->busy, 0);
    } else {
        go_busy(s, T_RESET_US);
    }
}

bool ibv_uc8253_is_busy(DeviceState *dev)
{
    IbvUc8253State *s = IBV_UC8253(dev);

    return s->busy_low && !s->rst_low;
}

int ibv_uc8253_frame_count(DeviceState *dev)
{
    return IBV_UC8253(dev)->frames;
}

/*
 * Panoul are alimentarea lui: resetul cipului nu-i schimbă starea. Doar
 * linia BUSY se anunță din nou, ca pinul să pornească de la nivelul bun.
 */
static void uc8253_reset_hold(Object *obj, ResetType type)
{
    IbvUc8253State *s = IBV_UC8253(obj);

    qemu_set_irq(s->busy, !s->busy_low);
}

static void uc8253_realize(SSIPeripheral *dev, Error **errp)
{
    IbvUc8253State *s = IBV_UC8253(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, busy_done, s);
    qdev_init_gpio_in_named(DEVICE(dev), dc_in, IBV_UC8253_DC, 1);
    qdev_init_gpio_in_named(DEVICE(dev), rst_in, IBV_UC8253_RST, 1);
    qdev_init_gpio_out_named(DEVICE(dev), &s->busy, IBV_UC8253_BUSY, 1);
    memset(s->shown, 0xff, sizeof s->shown);
    chip_reset(s, true);
}

static void uc8253_class_init(ObjectClass *klass, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = uc8253_realize;
    k->transfer = uc8253_transfer;
    k->cs_polarity = SSI_CS_LOW;
    RESETTABLE_CLASS(klass)->phases.hold = uc8253_reset_hold;
}

static const TypeInfo uc8253_info = {
    .name = TYPE_IBV_UC8253,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(IbvUc8253State),
    .class_init = uc8253_class_init,
};

static void uc8253_register_types(void)
{
    type_register_static(&uc8253_info);
}

type_init(uc8253_register_types)
