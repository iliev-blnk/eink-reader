#include "epd_uc8253.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "epd";

// Comenzile UC8253
#define CMD_PSR 0x00    // setarea panoului
#define CMD_POF 0x02    // oprirea alimentării panoului
#define CMD_PON 0x04    // pornirea alimentării panoului
#define CMD_DSLP 0x07   // somn adânc, cere codul de verificare 0xA5
#define CMD_DTM1 0x10   // RAM-ul de imagine „vechi”: ce e acum pe ecran
#define CMD_DRF 0x12    // reîmprospătarea ecranului
#define CMD_DTM2 0x13   // RAM-ul de imagine „nou”: ce trebuie să fie pe ecran
#define CMD_LUTC 0x20   // LUT-ul pentru VCOM
#define CMD_LUTWW 0x21  // LUT-urile pixelilor după perechea (vechi, nou) din RAM, vezi epd_gray_refresh
#define CMD_LUTKW 0x22
#define CMD_LUTWK 0x23
#define CMD_LUTKK 0x24
#define CMD_PLL 0x30    // frecvența cadrelor: 5 Hz × (valoare + 1)
#define CMD_CDI 0x50    // VCOM și intervalul datelor, chenarul
#define CMD_PTL 0x90    // fereastra parțială
#define CMD_PTIN 0x91   // intrarea în modul parțial
#define CMD_PTOUT 0x92  // ieșirea din modul parțial
#define CMD_CCSET 0xE0  // setarea cascadei; 0x02 = TSFIX: se folosește temperatura din TSSET
#define CMD_TSSET 0xE5  // temperatura impusă, alege forma de undă din OTP

// PSR, al doilea octet ca în exemplul producătorului pentru panoul ăsta.
// 0x1f: LUT din OTP, mod alb-negru, scanare în sus, deplasare la dreapta, booster pornit.
// Același lucru cu bitul 0 șters (0x1e) e un reset software.
#define PSR_NORMAL 0x1f
#define PSR_SOFT_RESET 0x1e
#define PSR_2 0x0d
// Ca PSR_NORMAL, dar cu REG=1: formele de undă vin din LUT-urile scrise prin 0x20..0x24.
#define PSR_REG_LUT 0x3f

// CDI: 0x97 face marginea albă (reîmprospătare completă), 0xD7 o lasă în aer
// ca să nu pâlpâie la reîmprospătarea parțială.
#define CDI_FULL 0x97
#define CDI_PARTIAL 0xD7

// Temperaturile forțate pentru formele de undă rapide (completă ~1,0 s, parțială ~0,35 s).
#define TSSET_FAST_FULL 0x5A
#define TSSET_PARTIAL 0x6E

// BUSY e în 0 cât lucrează controlerul. Timpi obișnuiți: pornire/oprire ~45 ms,
// completă rapidă ~1,0 s, completă normală ~3 s, parțială ~0,35 s.
#define BUSY_START_US 5000  // cât de repede trebuie să coboare BUSY după o comandă
#define TIMEOUT_RESET_MS 100
#define TIMEOUT_POWER_MS 300
#define TIMEOUT_FULL_MS 6000
#define TIMEOUT_PARTIAL_MS 2000

// Trecerea de gri. Un grup din LUT are 7 octeți: repetarea grupului, patru faze
// (nivelul în biții 7:6, cadrele în 5:0) și repetările celor două stări. În
// modul alb-negru LUT-ul VCOM și KW/WK/KK au 8 grupuri, WW are 6.
#define PLL_50HZ 0x09
#define LUT_LEN 56
#define LUTWW_LEN 42
#define LS_VSL 0x80  // nivelul VSL: împinge pixelul spre alb
#define GRAY_DARK_DEFAULT 4
#define GRAY_LIGHT_DEFAULT 10
#define GRAY_FRAMES_MAX 63

#define SPI_CHUNK 4092  // octeți pe tranzacție, încape în limita implicită a magistralei

static struct {
    epd_config_t cfg;
    spi_device_handle_t spi;
    SemaphoreHandle_t busy_sem;
    uint8_t *scratch;  // buffer DMA pentru scrierea ferestrelor
    bool asleep;       // în somn adânc: îi trebuie un reset hardware
    bool ram_valid;    // RAM-ul „vechi” se potrivește cu ecranul, se poate face reîmprospătare parțială
    uint8_t gray_dark, gray_light;  // cadrele de VSL pentru gri închis și gri deschis
    epd_timing_t timing;
} s = {.gray_dark = GRAY_DARK_DEFAULT, .gray_light = GRAY_LIGHT_DEFAULT};

static uint32_t since(int64_t t0)
{
    return (uint32_t)(esp_timer_get_time() - t0);
}

// Întreruperea e pe nivel (doar nivelul trezește cipul din somnul ușor), deci
// se oprește aici, altfel ar veni din nou cât timp BUSY stă în 1. Nu e în IRAM:
// serviciul de întreruperi e instalat fără ESP_INTR_FLAG_IRAM.
static void busy_isr(void *arg)
{
    gpio_intr_disable(s.cfg.busy);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s.busy_sem, &woken);
    portYIELD_FROM_ISR(woken);
}

// ---- SPI ----

static esp_err_t send(bool is_data, const uint8_t *buf, size_t len)
{
    gpio_set_level(s.cfg.dc, is_data);
    while (len > 0) {
        size_t n = len < SPI_CHUNK ? len : SPI_CHUNK;
        spi_transaction_t t = {.length = n * 8, .tx_buffer = buf};
        // Cu întreruperi pentru datele mari, ca procesorul să poată sta; prin
        // interogare pentru octeții scurți de comandă, unde pregătirea ar costa
        // mai mult decât transferul.
        esp_err_t err = n > 32 ? spi_device_transmit(s.spi, &t) : spi_device_polling_transmit(s.spi, &t);
        ESP_RETURN_ON_ERROR(err, TAG, "transferul SPI");
        buf += n;
        len -= n;
    }
    return ESP_OK;
}

static esp_err_t cmd(uint8_t c)
{
    return send(false, &c, 1);
}

static esp_err_t cmd_data(uint8_t c, const uint8_t *data, size_t len)
{
    ESP_RETURN_ON_ERROR(cmd(c), TAG, "comanda 0x%02x", c);
    return send(true, data, len);
}

static esp_err_t cmd_byte(uint8_t c, uint8_t d)
{
    return cmd_data(c, &d, 1);
}

// ---- BUSY ----

// Așteaptă până BUSY e în 1 (liber), dormind pe întreruperea de nivel înalt.
// Cât lucrează panoul (0,35 s parțial, 3 s complet) cipul poate intra în somnul
// ușor (FW-7): BUSY în 1 e atunci sursă de trezire. Doar pe durata așteptării:
// în restul timpului BUSY stă în 1 și ar trezi cipul imediat.
static esp_err_t wait_idle(int64_t deadline)
{
    xSemaphoreTake(s.busy_sem, 0);  // se aruncă o întrerupere veche
    gpio_wakeup_enable(s.cfg.busy, GPIO_INTR_HIGH_LEVEL);
    gpio_intr_enable(s.cfg.busy);
    esp_err_t err = ESP_OK;
    while (gpio_get_level(s.cfg.busy) == 0) {
        int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        xSemaphoreTake(s.busy_sem, pdMS_TO_TICKS(left_us / 1000) + 1);
        gpio_intr_enable(s.cfg.busy);  // oprită de busy_isr: dacă n-a fost BUSY, din nou
    }
    gpio_intr_disable(s.cfg.busy);
    gpio_wakeup_disable(s.cfg.busy);
    return err;
}

// După o comandă care pune controlerul la lucru: așteaptă ca BUSY să treacă în
// 0, apoi înapoi în 1. busy_us primește timpul de la comandă până la liber.
static esp_err_t wait_busy(const char *what, int timeout_ms, uint32_t *busy_us)
{
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(s.cfg.busy) != 0) {
        if (esp_timer_get_time() - t0 > BUSY_START_US) {
            ESP_LOGE(TAG, "%s: BUSY n-a coborât deloc, panoul nu răspunde", what);
            return ESP_ERR_INVALID_RESPONSE;
        }
        esp_rom_delay_us(10);
    }
    esp_err_t err = wait_idle(t0 + (int64_t)timeout_ms * 1000);
    if (busy_us) *busy_us = since(t0);
    if (err != ESP_OK) ESP_LOGE(TAG, "%s: BUSY e tot jos după %d ms", what, timeout_ms);
    return err;
}

// ---- panoul ----

static void hw_reset(void)
{
    gpio_hold_dis(s.cfg.rst);
    gpio_set_level(s.cfg.rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(s.cfg.rst, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(s.cfg.rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    s.asleep = false;
}

// Stare cunoscută: reset hardware la trezirea din somnul adânc, altfel reset
// software (care renunță și la o temperatură forțată), apoi setarea panoului.
static esp_err_t panel_setup(void)
{
    if (s.asleep) {
        hw_reset();
    } else {
        ESP_RETURN_ON_ERROR(cmd_data(CMD_PSR, (const uint8_t[]){PSR_SOFT_RESET, PSR_2}, 2), TAG, "resetarea software");
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_RETURN_ON_ERROR(wait_idle(esp_timer_get_time() + TIMEOUT_RESET_MS * 1000), TAG, "BUSY jos după reset");
    return cmd_data(CMD_PSR, (const uint8_t[]){PSR_NORMAL, PSR_2}, 2);
}

static esp_err_t power(bool on, uint32_t *busy_us)
{
    ESP_RETURN_ON_ERROR(cmd(on ? CMD_PON : CMD_POF), TAG, "comanda de alimentare");
    return wait_busy(on ? "pornirea alimentării" : "oprirea alimentării", TIMEOUT_POWER_MS, busy_us);
}

// Pornire, reîmprospătare, oprire. Oprește chiar și după ce reîmprospătarea a depășit timpul.
static esp_err_t run_refresh(epd_timing_t *t, int timeout_ms)
{
    ESP_RETURN_ON_ERROR(power(true, &t->power_on_us), TAG, "pornirea alimentării");
    esp_err_t err = cmd(CMD_DRF);
    if (err == ESP_OK) err = wait_busy("reîmprospătarea", timeout_ms, &t->refresh_us);
    esp_err_t off = power(false, &t->power_off_us);
    return err != ESP_OK ? err : off;
}

// x și w trebuie să fie multipli de 8. Coloana de final e inclusă, deci cei 3
// biți de jos ajung 1; ultimul octet (0x01) ține porțile scanând și în afara ferestrei.
static esp_err_t set_window(int x, int y, int w, int h)
{
    int xe = x + w - 1, ye = y + h - 1;
    const uint8_t d[7] = {x, xe, y >> 8, y & 0xff, ye >> 8, ye & 0xff, 0x01};
    return cmd_data(CMD_PTL, d, sizeof d);
}

// Trimite bufferul de lucru (rândurile ferestrei, unul după altul) într-unul din RAM-urile de imagine.
static esp_err_t send_ram(uint8_t ram, int x, int y, int w, int h)
{
    ESP_RETURN_ON_ERROR(cmd(CMD_PTIN), TAG, "intrarea în modul parțial");
    ESP_RETURN_ON_ERROR(set_window(x, y, w, h), TAG, "fereastra");
    ESP_RETURN_ON_ERROR(cmd(ram), TAG, "comanda RAM");
    ESP_RETURN_ON_ERROR(send(true, s.scratch, (size_t)(w / 8) * h), TAG, "datele imaginii");
    return cmd(CMD_PTOUT);
}

// Scrie o fereastră din framebuffer într-unul din RAM-urile de imagine.
static esp_err_t write_ram(uint8_t ram, const uint8_t *fb, int x, int y, int w, int h)
{
    const int stride = EPD_WIDTH / 8, bw = w / 8;
    for (int r = 0; r < h; r++) memcpy(s.scratch + r * bw, fb + (y + r) * stride + x / 8, bw);
    return send_ram(ram, x, y, w, h);
}

// Reîmprospătarea completă din OTP, cu ambele RAM-uri deja scrise.
static esp_err_t full_pass(epd_timing_t *t)
{
    if (s.cfg.fast_full) {
        ESP_RETURN_ON_ERROR(cmd_byte(CMD_CCSET, 0x02), TAG, "CCSET");
        ESP_RETURN_ON_ERROR(cmd_byte(CMD_TSSET, TSSET_FAST_FULL), TAG, "TSSET");
    }
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_CDI, CDI_FULL), TAG, "CDI");
    esp_err_t err = run_refresh(t, TIMEOUT_FULL_MS);
    if (s.cfg.fast_full && err == ESP_OK) err = panel_setup();  // înapoi la temperatura senzorului
    return err;
}

// Un LUT cu un singur grup, rulat o dată: faza 1-1 ține gray_dark cadre, faza
// 1-2 restul până la gray_light. Toate LUT-urile au aceleași durate, doar
// nivelurile diferă, ca fazele să rămână aliniate între pixeli și VCOM.
static esp_err_t send_lut(uint8_t c, size_t len, uint8_t ls1, uint8_t ls2)
{
    uint8_t lut[LUT_LEN] = {0};
    lut[0] = 1;
    lut[1] = ls1 | s.gray_dark;
    lut[2] = ls2 | (uint8_t)(s.gray_light - s.gray_dark);
    lut[5] = 1;
    return cmd_data(c, lut, len);
}

// ---- publice ----

esp_err_t epd_init(const epd_config_t *cfg)
{
    s.cfg = *cfg;
    s.asleep = true;  // stare necunoscută: se începe cu un reset hardware
    s.ram_valid = false;

    gpio_set_level(cfg->rst, 1);
    gpio_set_level(cfg->dc, 1);
    const gpio_config_t out = {
        .pin_bit_mask = BIT64(cfg->dc) | BIT64(cfg->rst),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "pinii DC/RST");
    // RST a fost ținut în 1 în ultimul somn adânc. Se eliberează abia acum, când
    // pinul e ieșire în 1, altfel ar coborî scurt în 0.
    gpio_hold_dis(cfg->rst);
    // Pull-up: un BUSY neconectat se citește ca liber, deci verificarea de
    // pornire de mai jos raportează „nu răspunde” în loc să se blocheze.
    const gpio_config_t in = {
        .pin_bit_mask = BIT64(cfg->busy),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,    // tipul (nivel înalt) îl pune wait_idle
    };
    ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "pinul BUSY");

    if (!s.busy_sem) s.busy_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s.busy_sem, ESP_ERR_NO_MEM, TAG, "semaforul");
    esp_err_t err = gpio_install_isr_service(0);
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG, "serviciul de întreruperi");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(cfg->busy, busy_isr, NULL), TAG, "întreruperea BUSY");
    gpio_intr_disable(cfg->busy);

    if (!s.scratch) s.scratch = heap_caps_malloc(EPD_FB_SIZE, MALLOC_CAP_DMA);
    ESP_RETURN_ON_FALSE(s.scratch, ESP_ERR_NO_MEM, TAG, "bufferul de lucru");

    const spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = cfg->clock_hz,
        .spics_io_num = cfg->cs,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(cfg->host, &dev, &s.spi), TAG, "dispozitivul SPI");

    ESP_RETURN_ON_ERROR(panel_setup(), TAG, "configurarea");
    uint32_t on_us = 0, off_us = 0;
    ESP_RETURN_ON_ERROR(power(true, &on_us), TAG, "verificarea pornirii");
    ESP_RETURN_ON_ERROR(power(false, &off_us), TAG, "verificarea opririi");
    ESP_LOGI(TAG, "panoul răspunde: pornire %lu us, oprire %lu us", (unsigned long)on_us,
             (unsigned long)off_us);
    return ESP_OK;
}

esp_err_t epd_full_refresh(const uint8_t *fb)
{
    int64_t t0 = esp_timer_get_time();
    epd_timing_t t = {.full = true, .w = EPD_WIDTH, .h = EPD_HEIGHT};
    if (s.asleep) ESP_RETURN_ON_ERROR(panel_setup(), TAG, "trezirea");

    // Ambele RAM-uri primesc imaginea nouă: forma de undă completă redesenează
    // fiecare pixel, iar după aceea „vechiul” se potrivește deja cu ecranul
    // pentru următoarea reîmprospătare parțială.
    int64_t w0 = esp_timer_get_time();
    ESP_RETURN_ON_ERROR(write_ram(CMD_DTM1, fb, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "RAM-ul vechi");
    ESP_RETURN_ON_ERROR(write_ram(CMD_DTM2, fb, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "RAM-ul nou");
    t.write_us = since(w0);

    esp_err_t err = full_pass(&t);
    s.ram_valid = err == ESP_OK;

    t.total_us = since(t0);
    s.timing = t;
    return err;
}

esp_err_t epd_partial_refresh(const uint8_t *fb, int x, int y, int w, int h)
{
    if (!s.ram_valid || s.asleep) return epd_full_refresh(fb);

    // Tăiere la marginile panoului, apoi lărgire la octeți întregi.
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > EPD_WIDTH) w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return ESP_OK;
    int x1 = (x + w + 7) & ~7;
    x &= ~7;
    w = x1 - x;

    int64_t t0 = esp_timer_get_time();
    epd_timing_t t = {.full = false, .x = x, .y = y, .w = w, .h = h};

    int64_t w0 = esp_timer_get_time();
    ESP_RETURN_ON_ERROR(write_ram(CMD_DTM2, fb, x, y, w, h), TAG, "RAM-ul nou");
    t.write_us = since(w0);

    ESP_RETURN_ON_ERROR(cmd(CMD_PTIN), TAG, "intrarea în modul parțial");
    ESP_RETURN_ON_ERROR(set_window(x, y, w, h), TAG, "fereastra");
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_CCSET, 0x02), TAG, "CCSET");
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_TSSET, TSSET_PARTIAL), TAG, "TSSET");
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_CDI, CDI_PARTIAL), TAG, "CDI");
    esp_err_t err = run_refresh(&t, TIMEOUT_PARTIAL_MS);
    if (err == ESP_OK) err = panel_setup();
    if (err == ESP_OK) err = cmd(CMD_PTOUT);

    // „Vechiul” ține pasul cu ecranul pentru următoarea reîmprospătare parțială.
    if (err == ESP_OK) {
        w0 = esp_timer_get_time();
        err = write_ram(CMD_DTM1, fb, x, y, w, h);
        t.write_us += since(w0);
    }
    s.ram_valid = err == ESP_OK;

    t.total_us = since(t0);
    s.timing = t;
    return err;
}

void epd_gray_frames(int dark, int light)
{
    if (dark < 1) dark = 1;
    if (dark > GRAY_FRAMES_MAX) dark = GRAY_FRAMES_MAX;
    if (light < dark) light = dark;
    if (light > GRAY_FRAMES_MAX) light = GRAY_FRAMES_MAX;
    s.gray_dark = dark;
    s.gray_light = light;
}

void epd_gray_get_frames(int *dark, int *light)
{
    *dark = s.gray_dark;
    *light = s.gray_light;
}

// Metoda în două treceri (ideea, nu codul, vine din Papyrix, MIT): întâi o
// reîmprospătare completă obișnuită desenează în negru tot ce nu e alb, apoi o
// trecere scurtă cu LUT-uri din registre dă pixelilor gri câteva cadre de VSL,
// care îi împinge spre alb. Gri închis primește gray_dark cadre, gri deschis
// gray_light.
//
// Perechea (vechi, nou) din RAM alege LUT-ul (CDI cu DDX=01): DTM1 primește
// planul lo, DTM2 planul hi, deci nivelul 0 cade pe KK, 1 pe WK, 2 pe KW, 3 pe
// WW. KK și WW țin pixelul pe 0 V, VCOM stă pe VCOM_DC.
//
// Neverificat pe panou: dacă repetarea 1 înseamnă o rulare sau două și câte
// cadre dau nuanțe care se deosebesc. De asta cadrele se reglează din
// epd_gray_frames (aplicația de punere în funcțiune le schimbă din butoane).
esp_err_t epd_gray_refresh(const uint8_t *hi, const uint8_t *lo)
{
    int64_t t0 = esp_timer_get_time();
    epd_timing_t t = {.full = true, .w = EPD_WIDTH, .h = EPD_HEIGHT};
    if (s.asleep) ESP_RETURN_ON_ERROR(panel_setup(), TAG, "trezirea");

    // Trecerea 1: alb doar unde ambele planuri sunt 1.
    int64_t w0 = esp_timer_get_time();
    for (int i = 0; i < EPD_FB_SIZE; i++) s.scratch[i] = hi[i] & lo[i];
    ESP_RETURN_ON_ERROR(send_ram(CMD_DTM1, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "RAM-ul vechi");
    ESP_RETURN_ON_ERROR(send_ram(CMD_DTM2, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "RAM-ul nou");
    t.write_us = since(w0);
    s.ram_valid = false;
    esp_err_t err = full_pass(&t);
    if (err != ESP_OK) return err;
    uint32_t refresh_us = t.refresh_us, on_us = t.power_on_us, off_us = t.power_off_us;

    // Trecerea 2: planurile în RAM-uri, apoi LUT-urile din registre.
    w0 = esp_timer_get_time();
    memcpy(s.scratch, lo, EPD_FB_SIZE);
    ESP_RETURN_ON_ERROR(send_ram(CMD_DTM1, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "planul lo");
    memcpy(s.scratch, hi, EPD_FB_SIZE);
    ESP_RETURN_ON_ERROR(send_ram(CMD_DTM2, 0, 0, EPD_WIDTH, EPD_HEIGHT), TAG, "planul hi");
    t.write_us += since(w0);

    ESP_RETURN_ON_ERROR(cmd_data(CMD_PSR, (const uint8_t[]){PSR_REG_LUT, PSR_2}, 2), TAG, "PSR");
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_PLL, PLL_50HZ), TAG, "PLL");
    ESP_RETURN_ON_ERROR(send_lut(CMD_LUTC, LUT_LEN, 0, 0), TAG, "LUTC");
    ESP_RETURN_ON_ERROR(send_lut(CMD_LUTWW, LUTWW_LEN, 0, 0), TAG, "LUTWW");
    ESP_RETURN_ON_ERROR(send_lut(CMD_LUTKW, LUT_LEN, LS_VSL, LS_VSL), TAG, "LUTKW");
    ESP_RETURN_ON_ERROR(send_lut(CMD_LUTWK, LUT_LEN, LS_VSL, 0), TAG, "LUTWK");
    ESP_RETURN_ON_ERROR(send_lut(CMD_LUTKK, LUT_LEN, 0, 0), TAG, "LUTKK");
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_CDI, CDI_PARTIAL), TAG, "CDI");
    err = run_refresh(&t, TIMEOUT_FULL_MS);
    // Resetul software readuce PSR pe OTP și uită LUT-urile; RAM-urile țin
    // planurile, nu ecranul, deci următoarea actualizare e completă.
    esp_err_t setup = panel_setup();
    if (err == ESP_OK) err = setup;

    t.refresh_us += refresh_us;
    t.power_on_us += on_us;
    t.power_off_us += off_us;
    t.total_us = since(t0);
    s.timing = t;
    return err;
}

esp_err_t epd_sleep(void)
{
    if (s.asleep) return ESP_OK;
    // Fiecare reîmprospătare se termină cu oprirea, deci controlerul e deja liber.
    ESP_RETURN_ON_ERROR(cmd_byte(CMD_DSLP, 0xA5), TAG, "somnul adânc");
    s.asleep = true;
    s.ram_valid = false;
    // Un RST lăsat în aer ar putea scoate panoul din somnul adânc cât doarme ESP32.
    gpio_hold_en(s.cfg.rst);
    return ESP_OK;
}

const epd_timing_t *epd_last_timing(void)
{
    return &s.timing;
}
