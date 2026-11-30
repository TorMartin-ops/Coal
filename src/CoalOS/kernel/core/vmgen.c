/**
 * @file vmgen.c
 * @brief VM generation counter and the restore notification (see vmgen.h).
 */
#define LOG_MODULE "vmgen"
#include <kernel/core/log.h>
#include <kernel/core/vmgen.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/lib/string.h>
#include <kernel/process/vdso.h>

static volatile uint64_t g_generation;
static volatile uint64_t g_restores;

uint64_t vmgen_generation(void) { return g_generation; }

void vmgen_restored(uint64_t generation, uint64_t unix_s, uint32_t unix_ns) {
    g_generation = generation;
    g_restores++;
    if (unix_s) clock_set_realtime_ns(unix_s * 1000000000ull + unix_ns);
    vdso_republish();                                    /* the time page carries the generation too */
    LOG_INFO("restored: generation %u", (unsigned)generation);
}

static size_t put_text(char *out, size_t size, size_t n, const char *t) {
    while (*t && n + 1 < size) out[n++] = *t++;
    return n;
}

static size_t put_number(char *out, size_t size, size_t n, uint64_t v) {
    char d[24];
    unsigned k = 0;

    do d[k++] = (char)('0' + v % 10); while ((v /= 10) != 0);
    while (k && n + 1 < size) out[n++] = d[--k];
    return n;
}

size_t vmgen_format(char *out, size_t size) {
    size_t n = put_text(out, size, 0, "generation ");

    n = put_number(out, size, n, g_generation);
    n = put_text(out, size, n, "\nrestores ");
    n = put_number(out, size, n, g_restores);
    n = put_text(out, size, n, "\n");
    out[n] = 0;
    return n;
}

static bool number(const char **p, const char *end, uint64_t *v) {
    uint64_t n = 0;
    bool any = false;

    while (*p < end && **p == ' ') (*p)++;
    while (*p < end && **p >= '0' && **p <= '9') { n = n * 10 + (uint64_t)(**p - '0'); (*p)++; any = true; }
    *v = n;
    return any;
}

bool vmgen_apply_text(const char *text, size_t len) {
    const char *p = text, *end = text + len;
    uint64_t gen, s, ns;

    if (!number(&p, end, &gen) || !number(&p, end, &s) || !number(&p, end, &ns) || ns >= 1000000000ull) return false;
    vmgen_restored(gen, s, (uint32_t)ns);
    return true;
}
