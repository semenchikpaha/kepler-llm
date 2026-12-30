// episode_consolidate.c — see include/episode_consolidate.h.
#include "episode_consolidate.h"

#include "agent_tools_internal.h"
#include "fast_memory.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sentinel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void episode_policy_default(EpisodePolicy *p) {
    if (!p) return;
    memset(p, 0, sizeof *p);
    p->window_sec = EPISODE_DEFAULT_WINDOW_SEC;
    p->min_age_sec = EPISODE_DEFAULT_MIN_AGE_SEC;
    snprintf(p->scope, sizeof p->scope, "sensors");
}

static void normalize_policy(EpisodePolicy *p) {
    EpisodePolicy d;
    episode_policy_default(&d);
    if (p->window_sec <= 0) p->window_sec = d.window_sec;
    if (p->min_age_sec < 0) p->min_age_sec = d.min_age_sec;
    if (!p->scope[0]) snprintf(p->scope, sizeof p->scope, "%s", d.scope);
}

typedef struct {
    int idx;
    long long wall_ms;
    unsigned long long seq;
    char event_id[SENSOR_EVENT_ID_MAX];
    char zone[SENSOR_ZONE_MAX];
    char category[SENTINEL_CATEGORY_MAX];
} EvRef;

static int ref_cmp(const void *a, const void *b) {
    const EvRef *x = (const EvRef *)a;
    const EvRef *y = (const EvRef *)b;
    int c = strcasecmp(x->zone, y->zone);
    if (c) return c;
    c = strcasecmp(x->category, y->category);
    if (c) return c;
    if (x->wall_ms != y->wall_ms) return x->wall_ms < y->wall_ms ? -1 : 1;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return strcmp(x->event_id, y->event_id);
}

static unsigned long long episode_hash(const char *zone, const char *category,
                                       long long start_ms) {
    char buf[256];
    int n = snprintf(buf, sizeof buf, "%s\n%s\n%lld", zone, category,
                     start_ms);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
    unsigned long long h = 1469598103934665603ULL;
    for (int i = 0; i < n; i++) {
        h ^= (unsigned char)buf[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void fmt_utc(long long ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    if (kl_time_utc(t, &tm) != 0 ||
        strftime(out, cap, "%Y-%m-%d %H:%M UTC", &tm) == 0)
        snprintf(out, cap, "%lld", ms);
}

static void sanitize_copy(const char *in, char *out, size_t cap) {
    size_t n = 0;
    if (!out || cap == 0) return;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f) c = ' ';
        out[n++] = (char)c;
    }
    out[n] = 0;
}

static size_t append_content(KlBuf *b, const char *s) {
    if (kl_buf_s(b, s) != 0) return 0;
    if (b->n >= EPISODE_CONTENT_MAX) return 0;
    return 1;
}

int episode_consolidate(const SensorRegistry *reg, const EpisodePolicy *policy,
                        long long now_ms, EpisodeReport *report, char *err,
                        size_t cap) {
    if (err && cap) err[0] = 0;
    if (report) memset(report, 0, sizeof *report);
    if (now_ms <= 0) now_ms = kl_real_ms();
    EpisodePolicy p;
    if (policy) p = *policy;
    else episode_policy_default(&p);
    normalize_policy(&p);

    SensorEvent *evs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *evs);
    EvRef *refs = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *refs);
    if (!evs || !refs) {
        free(evs);
        free(refs);
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    int n = fast_memory_read(evs, FAST_MEMORY_MAX_EVENTS, now_ms, err, cap);
    if (n < 0) {
        free(evs);
        free(refs);
        return -1;
    }
    long long cutoff = now_ms - (long long)p.min_age_sec * 1000LL;
    int nref = 0;
    int recent = 0;
    for (int i = 0; i < n; i++) {
        if (evs[i].wall_ms <= 0 || evs[i].wall_ms > cutoff) {
            recent++;
            continue;
        }
        EvRef *r = &refs[nref];
        memset(r, 0, sizeof *r);
        r->idx = i;
        r->wall_ms = evs[i].wall_ms;
        r->seq = evs[i].seq;
        snprintf(r->event_id, sizeof r->event_id, "%s", evs[i].event_id);
        snprintf(r->zone, sizeof r->zone, "%s",
                 evs[i].zone[0] ? evs[i].zone : "unknown");
        snprintf(r->category, sizeof r->category, "%s",
                 sentinel_category_of(evs[i].type));
        nref++;
    }
    if (report) report->recent_events = recent;
    if (nref == 0) {
        free(evs);
        free(refs);
        return 0;
    }
    qsort(refs, (size_t)nref, sizeof *refs, ref_cmp);

    int rc = 0;
    int i = 0;
    while (i < nref) {
        int j = i + 1;
        long long last_ms = refs[i].wall_ms;
        while (j < nref && !strcasecmp(refs[j].zone, refs[i].zone) &&
               !strcasecmp(refs[j].category, refs[i].category) &&
               refs[j].wall_ms - last_ms <= (long long)p.window_sec * 1000LL) {
            last_ms = refs[j].wall_ms;
            j++;
        }
        int count = j - i;
        long long start_ms = refs[i].wall_ms;
        long long end_ms = refs[j - 1].wall_ms;
        int severity = 0;
        for (int k = i; k < j; k++) {
            int sv = sentinel_severity_of(evs[refs[k].idx].type);
            if (sv > severity) severity = sv;
        }
        unsigned long long h = episode_hash(refs[i].zone, refs[i].category,
                                           start_ms);
        char key[32];
        snprintf(key, sizeof key, "ep-%016llx", h);

        if (report) {
            report->episodes++;
            report->considered_events += count;
        }

        char *has_err = NULL;
        int exists = agent_memory_has(key, p.scope, &has_err);
        if (exists < 0) {
            if (err) snprintf(err, cap, "%s",
                              has_err && *has_err ? has_err
                                                  : "memory lookup failed");
            free(has_err);
            rc = -1;
            break;
        }
        if (exists == 1) {
            if (report) report->skipped++;
            i = j;
            continue;
        }

        char start_s[48], end_s[48];
        fmt_utc(start_ms, start_s, sizeof start_s);
        fmt_utc(end_ms, end_s, sizeof end_s);
        KlBuf b = {0};
        char head[512];
        snprintf(head, sizeof head,
                 "Sensor episode: zone=%s category=%s severity=%d events=%d "
                 "from=%s to=%s\n",
                 refs[i].zone, refs[i].category, severity, count, start_s,
                 end_s);
        if (!append_content(&b, head)) goto oom;
        for (int k = i; k < j; k++) {
            const SensorEvent *ev = &evs[refs[k].idx];
            char alias[SENSOR_ALIAS_MAX];
            int sidx = reg ? sensor_find(reg, ev->sensor_id) : -1;
            if (sidx >= 0)
                snprintf(alias, sizeof alias, "%s", reg->sensors[sidx].alias);
            else
                snprintf(alias, sizeof alias, "%s", ev->sensor_id);
            char detail[SENSOR_DETAIL_MAX];
            sanitize_copy(ev->detail, detail, sizeof detail);
            char line[512];
            snprintf(line, sizeof line, "- %s %s (zone=%s) conf=%.2f: %s\n",
                     alias, ev->type[0] ? ev->type : "observation",
                     ev->zone[0] ? ev->zone : "unknown", ev->confidence,
                     detail[0] ? detail : "-");
            if (b.n + strlen(line) >= EPISODE_CONTENT_MAX) {
                const char *more = "- ...\n";
                if (b.n + strlen(more) < EPISODE_CONTENT_MAX)
                    append_content(&b, more);
                break;
            }
            if (!append_content(&b, line)) goto oom;
        }

        char tags[128];
        snprintf(tags, sizeof tags, "sensor,episode,%.*s",
                 SENTINEL_CATEGORY_MAX - 1, refs[i].category);
        char *mem_out = NULL, *mem_err = NULL;
        if (agent_memory_save(key, b.p ? b.p : "", p.scope, tags, 0,
                              &mem_out, &mem_err) != 0) {
            if (report) report->failed++;
            if (err)
                snprintf(err, cap, "%s",
                         mem_err && *mem_err ? mem_err
                                             : "memory save failed");
            free(mem_out);
            free(mem_err);
            kl_buf_free(&b);
            rc = -1;
            break;
        }
        free(mem_out);
        free(mem_err);
        kl_buf_free(&b);
        if (report) report->saved++;
        i = j;
        continue;
    oom:
        kl_buf_free(&b);
        if (report) report->failed++;
        if (err) snprintf(err, cap, "episode consolidation out of memory");
        rc = -1;
        break;
    }
    free(evs);
    free(refs);
    return rc;
}
