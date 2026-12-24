// agent_sysinfo.c — read-only native system facts for the local agent.
//
// Everything comes through the platform seam; no external helpers are
// involved. Values are best-effort: a section that is unavailable on this
// host is omitted instead of guessed.
#include "agent_tools_internal.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    char *p;
    size_t n, cap;
} SBuf;

static void sb_add(SBuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 512;
        while (nc < b->n + n + 1) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) return;
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void sb_line(SBuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list cp;
    va_copy(cp, ap);
    int need = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (need > 0) {
        char *tmp = malloc((size_t)need + 1);
        if (tmp) {
            vsnprintf(tmp, (size_t)need + 1, fmt, ap);
            sb_add(b, tmp, (size_t)need);
            free(tmp);
        }
    }
    va_end(ap);
}

static void trim_tail(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                 s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
}

static void fmt_size(unsigned long long bytes, char *out, size_t cap) {
    const double gib = 1024.0 * 1024.0 * 1024.0;
    const double tib = gib * 1024.0;
    if (bytes >= (unsigned long long)(1024.0 * 1024.0 * 1024.0 * 1024.0))
        snprintf(out, cap, "%.1f TiB", (double)bytes / tib);
    else if (bytes >= 1024ULL * 1024 * 1024)
        snprintf(out, cap, "%.1f GiB", (double)bytes / gib);
    else
        snprintf(out, cap, "%.0f MiB", (double)bytes / (1024.0 * 1024.0));
}

static void add_memory(SBuf *b) {
    KlPlatformMemory m;
    if (kl_platform_memory(&m) != 0 || !m.total_bytes) return;
    unsigned long long mem_total = m.total_bytes;
    unsigned long long mem_avail = m.available_bytes;
    char total[32], used[32], avail[32];
    fmt_size(mem_total, total, sizeof total);
    fmt_size(mem_total > mem_avail ? mem_total - mem_avail : 0,
             used, sizeof used);
    fmt_size(mem_avail, avail, sizeof avail);
    sb_line(b, "memory: %s total, %s used, %s available\n", total, used, avail);
    if (m.swap_total_bytes) {
        char st[32], su[32];
        fmt_size(m.swap_total_bytes, st, sizeof st);
        fmt_size(m.swap_total_bytes > m.swap_free_bytes
                     ? m.swap_total_bytes - m.swap_free_bytes : 0,
                 su, sizeof su);
        sb_line(b, "swap: %s total, %s used\n", st, su);
    }
}

static void add_disk(SBuf *b) {
    char home[4096];
    const char *path = kl_platform_home_dir(home, sizeof home) == 0 ? home : ".";
    unsigned long long total = 0, freeb = 0;
    if (kl_platform_disk(path, &total, &freeb) != 0) return;
    char t[32], f[32];
    fmt_size(total, t, sizeof t);
    fmt_size(freeb, f, sizeof f);
    sb_line(b, "disk %s: %s total, %s free\n", path, t, f);
}

static void add_battery(SBuf *b) {
    int pct = -1;
    char status[64] = "";
    if (kl_platform_battery(&pct, status, sizeof status) != 0) return;
    sb_line(b, "battery: %d%% (%s)\n", pct,
            status[0] ? status : "unknown");
}

int agent_system_info(char **out) {
    if (out) *out = NULL;
    if (!out) return -1;
    KlPlatformSystem ps;
    char serr[128] = "";
    if (kl_platform_system(&ps, serr, sizeof serr) != 0) {
        *out = kl_asprintf("ERROR: %s", serr[0] ? serr : "system info failed");
        return -1;
    }
    SBuf b = {0};
    sb_line(&b, "host: %s\n", ps.host);
    sb_line(&b, "os: %s %s\n", ps.os, ps.machine);
    sb_line(&b, "kernel: %s\n", ps.kernel);
    long up = kl_platform_uptime_sec();
    if (up >= 0) {
        long days = up / 86400, hours = (up % 86400) / 3600;
        long mins = (up % 3600) / 60, secs = up % 60;
        if (days > 0) sb_line(&b, "uptime: %ldd %ldh %ldm\n", days, hours, mins);
        else if (hours > 0) sb_line(&b, "uptime: %ldh %ldm\n", hours, mins);
        else sb_line(&b, "uptime: %ldm %lds\n", mins, secs);
    }
    double load[3];
    if (kl_platform_load_average(load) == 0)
        sb_line(&b, "load: %.2f %.2f %.2f\n", load[0], load[1], load[2]);
    char cpu[256];
    if (kl_platform_cpu_model(cpu, sizeof cpu) == 0)
        sb_line(&b, "cpu: %s\n", cpu);
    add_memory(&b);
    add_disk(&b);
    add_battery(&b);
    time_t now = time(NULL);
    struct tm tmv;
    char when[64] = "";
    if (kl_time_local(now, &tmv) == 0 && strftime(when, sizeof when,
                                            "%Y-%m-%d %H:%M:%S %Z", &tmv) > 0)
        sb_line(&b, "time: %s\n", when);
    if (!b.p) {
        *out = strdup("ERROR: out of memory");
        return -1;
    }
    trim_tail(b.p);
    *out = b.p;
    return 0;
}
