// Căderea de curent simulată, pentru testul `cadere` (sim/test/crash.py). Se
// leagă doar în `sim-crash`, cu `-Wl,--wrap=` pentru fopen, fwrite, fclose,
// remove și rename: fiecare apel care schimbă ceva pe card e un pas numărat.
//
//   IBV_CRASH_ROOT=CARD   doar căile din CARD contează; perf/ și sim-settings nu
//                         (jurnalul de măsurători și NVS-ul de pe dispozitiv)
//   IBV_CRASH_AT=N        la pasul N procesul se oprește cu _exit(99), înainte
//                         ca pasul să se facă; la un fwrite, după ce a ajuns pe
//                         card doar prima jumătate a octeților
//   IBV_CRASH_LOG=FIȘIER  fiecare pas, ca „N tip cale”, ca testul să știe unde
//                         începe fiecare scriere
//
// Datele rămase în bufferele stdio se pierd la _exit, ca pe un card cu fișierul
// neînchis. Ce nu modelează: FATFS însuși (o redenumire întreruptă la jumătate
// lasă două intrări de director către aceleași clustere), scrierile reordonate
// de card.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

FILE *__real_fopen(const char *path, const char *mode);
size_t __real_fwrite(const void *p, size_t size, size_t n, FILE *f);
int __real_fclose(FILE *f);
int __real_remove(const char *path);
int __real_rename(const char *from, const char *to);

#define TRACKED 8

static struct {
    FILE *f;
    char path[256];
} s_open[TRACKED];
static long s_step, s_at = -1;
static const char *s_root;
static size_t s_root_len;
static FILE *s_log;
static int s_ready;

static void setup(void)
{
    if (s_ready) return;
    s_ready = 1;
    s_root = getenv("IBV_CRASH_ROOT");
    if (s_root) s_root_len = strlen(s_root);
    const char *at = getenv("IBV_CRASH_AT");
    if (at) s_at = atol(at);
    const char *log = getenv("IBV_CRASH_LOG");
    if (log) s_log = __real_fopen(log, "w");
}

static int on_card(const char *path)
{
    setup();
    if (!s_root || strncmp(path, s_root, s_root_len) || path[s_root_len] != '/') return 0;
    return !strstr(path, "/perf/") && !strstr(path, "sim-settings");
}

// Un pas: îl scrie în jurnal și spune dacă acum cade curentul.
static int step(const char *kind, const char *path)
{
    s_step++;
    if (s_log) {
        fprintf(s_log, "%ld %s %s\n", s_step, kind, path + s_root_len);
        fflush(s_log);
    }
    return s_step == s_at;
}

static int slot(FILE *f)
{
    for (int i = 0; i < TRACKED; i++)
        if (f && s_open[i].f == f) return i;
    return -1;
}

FILE *__wrap_fopen(const char *path, const char *mode)
{
    int writes = strpbrk(mode, "wa+") != NULL;
    if (!writes || !on_card(path)) return __real_fopen(path, mode);
    if (step("deschide", path)) _exit(99);
    FILE *f = __real_fopen(path, mode);
    for (int i = 0; f && i < TRACKED; i++)
        if (!s_open[i].f) {
            s_open[i].f = f;
            snprintf(s_open[i].path, sizeof s_open[i].path, "%s", path);
            break;
        }
    return f;
}

size_t __wrap_fwrite(const void *p, size_t size, size_t n, FILE *f)
{
    int i = slot(f);
    if (i >= 0 && step("scrie", s_open[i].path)) {
        __real_fwrite(p, 1, size * n / 2, f);
        fflush(f);
        _exit(99);
    }
    return __real_fwrite(p, size, n, f);
}

int __wrap_fclose(FILE *f)
{
    int i = slot(f);
    if (i >= 0) {
        if (step("închide", s_open[i].path)) _exit(99);
        s_open[i].f = NULL;
    }
    return __real_fclose(f);
}

int __wrap_remove(const char *path)
{
    if (on_card(path) && step("șterge", path)) _exit(99);
    return __real_remove(path);
}

int __wrap_rename(const char *from, const char *to)
{
    if (on_card(from) && step("redenumește", from)) _exit(99);
    return __real_rename(from, to);
}
