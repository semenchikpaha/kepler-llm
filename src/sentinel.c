// sentinel.c — see include/sentinel.h.
#include "sentinel.h"

#include "kl_platform.h"
#include "kl_util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const SentinelCategoryDef k_categories[SENTINEL_CATEGORY_COUNT] = {
    {"noise", 0, SENTINEL_DROP, 0, "ordinary noise"},
    {"smoke", 2, SENTINEL_ESCALATE, 1, "smoke/gas requires verification"},
    {"fire", 2, SENTINEL_ESCALATE, 1, "fire requires verification"},
    {"water", 2, SENTINEL_ESCALATE, 1, "water/leak requires verification"},
    {"fall", 2, SENTINEL_ESCALATE, 1, "fall requires verification"},
    {"intrusion", 1, SENTINEL_ESCALATE, 1, "possible intrusion"},
    {"sound_anomaly", 1, SENTINEL_ESCALATE, 0, "unusual sound"},
    {"door", 1, SENTINEL_RECORD, 0, "door/contact event"},
    {"person", 0, SENTINEL_RECORD, 0, "person observed"},
    {"motion", 0, SENTINEL_RECORD, 0, "motion observed"},
    {"observation", 0, SENTINEL_RECORD, 0, "observation recorded"},
};

static const SentinelCategoryDef *sentinel_classify(const char *type) {
    if (!type) type = "";
    if (kl_ci_contains(type, "noise") || kl_ci_contains(type, "silence") ||
        kl_ci_contains(type, "normal"))
        return &k_categories[0];
    if (kl_ci_contains(type, "smoke") || kl_ci_contains(type, "gas"))
        return &k_categories[1];
    if (kl_ci_contains(type, "fire") || kl_ci_contains(type, "flame"))
        return &k_categories[2];
    if (kl_ci_contains(type, "water") || kl_ci_contains(type, "leak") ||
        kl_ci_contains(type, "flood"))
        return &k_categories[3];
    if (kl_ci_contains(type, "fall"))
        return &k_categories[4];
    if (kl_ci_contains(type, "forced") || kl_ci_contains(type, "break") ||
        kl_ci_contains(type, "intruder") || kl_ci_contains(type, "stranger") ||
        kl_ci_contains(type, "unknown_person"))
        return &k_categories[5];
    if (kl_ci_contains(type, "glass") || kl_ci_contains(type, "sound") ||
        kl_ci_contains(type, "cry") || kl_ci_contains(type, "scream") ||
        kl_ci_contains(type, "bang") || kl_ci_contains(type, "gun") ||
        kl_ci_contains(type, "alarm") || kl_ci_contains(type, "anomaly"))
        return &k_categories[6];
    if (kl_ci_contains(type, "door") || kl_ci_contains(type, "window") ||
        kl_ci_contains(type, "contact"))
        return &k_categories[7];
    if (kl_ci_contains(type, "person") || kl_ci_contains(type, "face") ||
        kl_ci_contains(type, "presence"))
        return &k_categories[8];
    if (kl_ci_contains(type, "motion") || kl_ci_contains(type, "move") ||
        kl_ci_contains(type, "tick"))
        return &k_categories[9];
    return &k_categories[10];
}

int sentinel_category_count(void) { return SENTINEL_CATEGORY_COUNT; }

const SentinelCategoryDef *sentinel_category_def(int idx) {
    if (idx < 0 || idx >= SENTINEL_CATEGORY_COUNT) return NULL;
    return &k_categories[idx];
}

int sentinel_category_index(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < SENTINEL_CATEGORY_COUNT; i++)
        if (!strcasecmp(k_categories[i].name, name)) return i;
    return -1;
}

const char *sentinel_action_name(SentinelAction a) {
    switch (a) {
    case SENTINEL_DROP: return "drop";
    case SENTINEL_RECORD: return "record";
    case SENTINEL_ESCALATE: return "escalate";
    default: return "unknown";
    }
}

int sentinel_action_from_name(const char *name, SentinelAction *out) {
    if (!name || !*name) return -1;
    SentinelAction a;
    if (!strcasecmp(name, "drop") || !strcasecmp(name, "ignore")) {
        a = SENTINEL_DROP;
    } else if (!strcasecmp(name, "record") || !strcasecmp(name, "log")) {
        a = SENTINEL_RECORD;
    } else if (!strcasecmp(name, "escalate") ||
               !strcasecmp(name, "alert")) {
        a = SENTINEL_ESCALATE;
    } else {
        return -1;
    }
    if (out) *out = a;
    return 0;
}

SentinelAction sentinel_policy_action_for(const SentinelPolicy *p,
                                          const char *category) {
    int idx = sentinel_category_index(category);
    if (idx < 0) return SENTINEL_RECORD;
    if (p && (p->override_mask & (1u << idx))) {
        SentinelAction a = p->override_action[idx];
        if (a == SENTINEL_DROP || a == SENTINEL_RECORD ||
            a == SENTINEL_ESCALATE)
            return a;
    }
    return k_categories[idx].action;
}

int sentinel_policy_set_override(SentinelPolicy *p, const char *category,
                                 SentinelAction action, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!p) return -1;
    int idx = sentinel_category_index(category);
    if (idx < 0) {
        if (err) snprintf(err, cap, "unknown category %s",
                          category ? category : "");
        return -1;
    }
    if (action != SENTINEL_DROP && action != SENTINEL_RECORD &&
        action != SENTINEL_ESCALATE) {
        if (err) snprintf(err, cap, "invalid action for category %s",
                          k_categories[idx].name);
        return -1;
    }
    if (k_categories[idx].safety_critical && action != SENTINEL_ESCALATE) {
        if (err)
            snprintf(err, cap,
                     "safety-critical category %s cannot be set to %s",
                     k_categories[idx].name, sentinel_action_name(action));
        return -1;
    }
    p->override_action[idx] = action;
    p->override_mask |= (1u << idx);
    return 0;
}

int sentinel_policy_clear_override(SentinelPolicy *p, const char *category) {
    if (!p) return -1;
    int idx = sentinel_category_index(category);
    if (idx < 0) return -1;
    p->override_mask &= ~(1u << idx);
    return 0;
}

const char *sentinel_category_of(const char *type) {
    return sentinel_classify(type)->name;
}

int sentinel_severity_of(const char *type) {
    return sentinel_classify(type)->severity;
}

void sentinel_policy_default(SentinelPolicy *p) {
    if (!p) return;
    memset(p, 0, sizeof *p);
    p->min_confidence = 0.35f;
    p->dedup_window_sec = 5;
    p->neighbor_window_sec = 30;
    p->fast_ttl_sec = SENSOR_EVENT_DEFAULT_TTL_SEC;
}

static void normalize_policy(SentinelPolicy *p) {
    SentinelPolicy d;
    sentinel_policy_default(&d);
    if (!p) return;
    if (!isfinite(p->min_confidence) || p->min_confidence <= 0.0f)
        p->min_confidence = d.min_confidence;
    if (p->dedup_window_sec <= 0) p->dedup_window_sec = d.dedup_window_sec;
    if (p->neighbor_window_sec <= 0)
        p->neighbor_window_sec = d.neighbor_window_sec;
    if (p->fast_ttl_sec <= 0) p->fast_ttl_sec = d.fast_ttl_sec;
    for (int i = 0; i < SENTINEL_CATEGORY_COUNT; i++) {
        if (!(p->override_mask & (1u << i))) continue;
        SentinelAction a = p->override_action[i];
        if ((a != SENTINEL_DROP && a != SENTINEL_RECORD &&
             a != SENTINEL_ESCALATE) ||
            (k_categories[i].safety_critical && a != SENTINEL_ESCALATE))
            p->override_mask &= ~(1u << i);
    }
}

static void gen_escalation_id(char *out, size_t cap) {
    unsigned char b[8];
    if (kl_random_bytes(b, sizeof b) != 0) {
        snprintf(out, cap, "esc-%lld", kl_real_ms());
        return;
    }
    snprintf(out, cap, "esc-%02x%02x%02x%02x%02x%02x%02x%02x", b[0], b[1],
             b[2], b[3], b[4], b[5], b[6], b[7]);
}

static int ev_cmp(const void *a, const void *b) {
    const SensorEvent *x = (const SensorEvent *)a;
    const SensorEvent *y = (const SensorEvent *)b;
    if (x->wall_ms != y->wall_ms) return x->wall_ms < y->wall_ms ? -1 : 1;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return strcmp(x->event_id, y->event_id);
}

// Model reasons and messages are untrusted text: collapse control bytes and
// repeated spaces, trim, and truncate on a UTF-8 boundary.
static void sanitize_model_text(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!in) return;
    size_t n = 0;
    int pending_space = 0;
    for (const unsigned char *p = (const unsigned char *)in;
         *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f) c = ' ';
        if (c == ' ') {
            if (n > 0) pending_space = 1;
            continue;
        }
        if (pending_space && n + 1 < cap) {
            out[n++] = ' ';
            pending_space = 0;
        }
        out[n++] = (char)c;
    }
    out[n] = 0;
    if (n == cap - 1) {
        while (n > 0 && ((unsigned char)out[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0) {
            unsigned char lead = (unsigned char)out[n - 1];
            size_t need = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2
                        : (lead & 0xF0) == 0xE0 ? 3
                        : (lead & 0xF8) == 0xF0 ? 4 : 1;
            size_t have = (size_t)(cap - 1) - (n - 1);
            if (have < need) { n--; }
        }
        out[n] = 0;
    }
}

static int within_window(long long ev_ms, long long now, int sec) {
    if (ev_ms <= 0) return 0;
    long long diff = now - ev_ms;
    if (diff < -5000) return 0; // clearly in the future
    if (diff < 0) diff = 0;
    return diff <= (long long)sec * 1000LL;
}

static int pool_has(const SensorEvent *pool, int n, const char *event_id) {
    for (int i = 0; i < n; i++)
        if (!strcmp(pool[i].event_id, event_id)) return 1;
    return 0;
}

static int add_pool(SensorEvent *pool, int cap, int *n,
                    const SensorEvent *ev) {
    if (*n >= cap) return 0;
    pool[(*n)++] = *ev;
    return 1;
}

int sentinel_evaluate_ex(const SensorRegistry *reg,
                         const SensorEvent *candidate,
                         const SentinelPolicy *policy,
                         SentinelNeighborProbeFn probe, void *ctx,
                         SentinelModelFn model, void *model_ctx,
                         SentinelEscalation *escalation,
                         SentinelResult *result, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (escalation) memset(escalation, 0, sizeof *escalation);
    if (!result) {
        if (err) snprintf(err, cap, "sentinel: result required");
        return -1;
    }
    memset(result, 0, sizeof *result);
    if (!reg || !candidate || !candidate->sensor_id[0] ||
        !candidate->type[0]) {
        if (err) snprintf(err, cap, "invalid sentinel arguments");
        return -1;
    }
    SentinelPolicy p = policy ? *policy : (SentinelPolicy){0};
    normalize_policy(&p);
    SensorEvent root = *candidate;
    long long now = root.wall_ms > 0 ? root.wall_ms : kl_real_ms();
    root.wall_ms = now;
    if (root.ttl_sec <= 0) root.ttl_sec = SENSOR_EVENT_DEFAULT_TTL_SEC;

    const SentinelCategoryDef *cls = sentinel_classify(root.type);
    SentinelAction action = sentinel_policy_action_for(&p, cls->name);
    snprintf(result->category, sizeof result->category, "%s", cls->name);
    result->severity = cls->severity;

    int idx = sensor_find(reg, root.sensor_id);
    if (idx < 0) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason, "unknown sensor");
        return 0;
    }
    const SensorInfo *src = &reg->sensors[idx];
    if (sensor_event_allowed(reg, &root) != 1) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason,
                 "sensor muted or private zone");
        return 0;
    }
    if (!root.zone[0]) snprintf(root.zone, sizeof root.zone, "%s", src->zone);
    if (action == SENTINEL_DROP) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason, "%s", cls->reason);
        return 0;
    }
    if (!isfinite(root.confidence) ||
        root.confidence < p.min_confidence) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason,
                 "low confidence below threshold");
        return 0;
    }

    SensorEvent *recent = calloc(FAST_MEMORY_MAX_EVENTS, sizeof *recent);
    if (!recent) {
        if (err) snprintf(err, cap, "out of memory");
        return -1;
    }
    int recent_n = fast_memory_read(recent, FAST_MEMORY_MAX_EVENTS, now, err,
                                    cap);
    if (recent_n < 0) {
        free(recent);
        return -1;
    }

    // Duplicate suppression: same event id, or same category in the same or
    // an adjacent zone within the dedup window.
    for (int i = 0; i < recent_n; i++) {
        if (!strcmp(recent[i].event_id, root.event_id)) {
            result->duplicate = 1;
            break;
        }
        const SentinelCategoryDef *rc = sentinel_classify(recent[i].type);
        if (strcmp(rc->name, cls->name) != 0) continue;
        if (strcmp(recent[i].sensor_id, root.sensor_id) != 0 &&
            !sensor_zones_connected(reg, recent[i].zone, root.zone))
            continue;
        if (within_window(recent[i].wall_ms, now, p.dedup_window_sec)) {
            result->duplicate = 1;
            break;
        }
    }
    if (result->duplicate) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason,
                 "duplicate within %d s window", p.dedup_window_sec);
        free(recent);
        return 0;
    }

    // Optional small-model triage for non-safety categories, after all
    // deterministic gates (privacy/mute, confidence, policy drop, dedup).
    // Safety-critical categories always keep the deterministic escalation and
    // advisory errors fall back to it.
    char model_reason[SENTINEL_REASON_MAX] = "";
    int model_used = 0;
    if (model && !cls->safety_critical && action != SENTINEL_DROP) {
        SentinelModelAdvice adv;
        memset(&adv, 0, sizeof adv);
        SentinelResult base = *result;
        base.action = action;
        base.recorded = 0;
        snprintf(base.reason, sizeof base.reason, "%s", cls->reason);
        if (model(&root, &p, &base, model_ctx, &adv) == 0 &&
            (adv.action == SENTINEL_DROP || adv.action == SENTINEL_RECORD ||
             adv.action == SENTINEL_ESCALATE)) {
            action = adv.action;
            model_used = 1;
            sanitize_model_text(adv.reason, model_reason, sizeof model_reason);
        }
    }
    result->model_used = model_used;
    if (action == SENTINEL_DROP) {
        result->action = SENTINEL_DROP;
        snprintf(result->reason, sizeof result->reason, "%s",
                 model_reason[0] ? model_reason
                                 : (model_used ? "model dropped event"
                                               : cls->reason));
        free(recent);
        return 0;
    }

    if (fast_memory_add_at(&root, p.fast_ttl_sec, now, err, cap) != 0) {
        free(recent);
        return -1;
    }
    result->recorded = 1;

    if (action == SENTINEL_RECORD) {
        result->action = SENTINEL_RECORD;
        snprintf(result->reason, sizeof result->reason, "%s",
                 model_reason[0] ? model_reason : cls->reason);
        free(recent);
        return 0;
    }

    // Escalation: freeze a window of the root event, recent neighbor context
    // from fast memory and fresh neighbor-sensor observations.
    int pool_cap = FAST_MEMORY_MAX_EVENTS + 1 + 4 * SENSOR_MAX;
    SensorEvent *pool = calloc((size_t)pool_cap, sizeof *pool);
    if (!pool) {
        if (err) snprintf(err, cap, "out of memory");
        free(recent);
        return -1;
    }
    int pool_n = 0;
    add_pool(pool, pool_cap, &pool_n, &root);

    for (int i = 0; i < recent_n; i++) {
        if (!within_window(recent[i].wall_ms, now,
                           p.neighbor_window_sec))
            continue;
        if (strcmp(recent[i].sensor_id, root.sensor_id) != 0 &&
            !sensor_zones_connected(reg, recent[i].zone, root.zone))
            continue;
        add_pool(pool, pool_cap, &pool_n, &recent[i]);
    }

    int nb_idx[SENSOR_MAX];
    int nb_n = sensor_neighbors(reg, root.sensor_id, nb_idx, SENSOR_MAX);
    for (int i = 0; i < nb_n; i++) {
        const SensorInfo *nb = &reg->sensors[nb_idx[i]];
        if (sensor_is_muted(nb, nb->zone)) continue;
        result->neighbor_sensors++;
        if (!probe) continue;
        SensorEvent obs[4];
        memset(obs, 0, sizeof obs);
        int k = probe(nb, reg, obs, 4, now, ctx);
        if (k <= 0) continue;
        if (k > 4) k = 4;
        for (int j = 0; j < k; j++) {
            SensorEvent o = obs[j];
            if (!o.event_id[0] || !o.type[0]) continue;
            if (!o.sensor_id[0])
                snprintf(o.sensor_id, sizeof o.sensor_id, "%s", nb->sensor_id);
            if (strcmp(o.sensor_id, nb->sensor_id) != 0) continue;
            if (!o.modality[0])
                snprintf(o.modality, sizeof o.modality, "unknown");
            if (!o.zone[0])
                snprintf(o.zone, sizeof o.zone, "%s", nb->zone);
            if (o.wall_ms <= 0) o.wall_ms = now;
            if (o.mono_ms <= 0) o.mono_ms = now;
            if (o.ttl_sec <= 0) o.ttl_sec = SENSOR_EVENT_DEFAULT_TTL_SEC;
            if (sensor_event_allowed(reg, &o) != 1) continue;
            if (!isfinite(o.confidence) || o.confidence < p.min_confidence)
                continue;
            if (fast_memory_add_at(&o, p.fast_ttl_sec, now, err, cap) != 0) {
                free(pool);
                free(recent);
                return -1;
            }
            result->neighbor_events++;
            if (!pool_has(pool, pool_n, o.event_id))
                add_pool(pool, pool_cap, &pool_n, &o);
        }
    }

    qsort(pool, (size_t)pool_n, sizeof *pool, ev_cmp);
    int start = pool_n > SENTINEL_WINDOW_MAX
                    ? pool_n - SENTINEL_WINDOW_MAX
                    : 0;

    if (escalation) {
        gen_escalation_id(escalation->escalation_id,
                          sizeof escalation->escalation_id);
        snprintf(escalation->root_event_id,
                 sizeof escalation->root_event_id, "%s", root.event_id);
        snprintf(escalation->category, sizeof escalation->category, "%s",
                 cls->name);
        escalation->severity = cls->severity;
        snprintf(escalation->reason, sizeof escalation->reason, "%s",
                 model_reason[0] ? model_reason : cls->reason);
        escalation->neighbor_sensors_checked = result->neighbor_sensors;
        escalation->neighbor_observations = result->neighbor_events;
        escalation->created_ms = now;
        int w = 0;
        for (int i = start; i < pool_n; i++) {
            if (w >= SENTINEL_WINDOW_MAX) break;
            escalation->window[w++] = pool[i];
        }
        int has_root = 0;
        for (int i = 0; i < w; i++)
            if (!strcmp(escalation->window[i].event_id, root.event_id))
                has_root = 1;
        if (!has_root && w > 0) {
            escalation->window[0] = root;
            qsort(escalation->window, (size_t)w, sizeof *escalation->window,
                  ev_cmp);
        }
        escalation->window_count = w;
    }
    result->action = SENTINEL_ESCALATE;
    snprintf(result->reason, sizeof result->reason,
             "%s; %d neighbor observation%s",
             model_reason[0] ? model_reason : cls->reason,
             result->neighbor_events,
             result->neighbor_events == 1 ? "" : "s");
    free(pool);
    free(recent);
    return 0;
}

int sentinel_evaluate(const SensorRegistry *reg, const SensorEvent *candidate,
                      const SentinelPolicy *policy,
                      SentinelNeighborProbeFn probe, void *ctx,
                      SentinelEscalation *escalation,
                      SentinelResult *result, char *err, size_t cap) {
    return sentinel_evaluate_ex(reg, candidate, policy, probe, ctx, NULL, NULL,
                                escalation, result, err, cap);
}
