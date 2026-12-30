// deliberator.c — see include/deliberator.h.
#include "deliberator.h"

#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

void deliberator_policy_default(DeliberatorPolicy *p) {
    if (!p) return;
    memset(p, 0, sizeof *p);
    snprintf(p->contact_target, sizeof p->contact_target, "owner");
    p->mic_capture_sec = 8;
    p->user_confidence = 0.4f;
}

static void normalize_policy(DeliberatorPolicy *p) {
    DeliberatorPolicy d;
    deliberator_policy_default(&d);
    if (!p->contact_target[0])
        snprintf(p->contact_target, sizeof p->contact_target, "%s",
                 d.contact_target);
    if (p->mic_capture_sec <= 0) p->mic_capture_sec = d.mic_capture_sec;
    if (p->mic_capture_sec > 60) p->mic_capture_sec = 60;
    if (!isfinite(p->user_confidence) || p->user_confidence <= 0.0f)
        p->user_confidence = d.user_confidence;
}

// Model text is untrusted: collapse control bytes/spaces, trim and truncate
// on a UTF-8 boundary.
static void sanitize_model_message(const char *in, char *out, size_t cap) {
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

static int kind_is(const SensorInfo *s, const char *kind) {
    return s && !strcasecmp(s->kind, kind);
}

static int sensor_available(const SensorInfo *s) {
    if (!s) return 0;
    if (sensor_is_muted(s, s->zone)) return 0;
    if (!strcasecmp(s->health, "offline")) return 0;
    return 1;
}

// First available device of `kind` in `zone`, else in an adjacent zone.
static const SensorInfo *nearest_device(const SensorRegistry *reg,
                                        const char *kind, const char *zone) {
    if (!reg || !zone || !*zone) return NULL;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < reg->nsensors; i++) {
            const SensorInfo *s = &reg->sensors[i];
            if (!kind_is(s, kind) || !sensor_available(s)) continue;
            int match = pass == 0 ? !strcasecmp(s->zone, zone)
                                  : sensor_zones_connected(reg, s->zone, zone);
            if (match) return s;
        }
    }
    return NULL;
}

static int device_exact_zone(const SensorRegistry *reg, const char *kind,
                             const char *zone, const SensorInfo **out, int max) {
    int n = 0;
    if (!reg || !out || max <= 0) return 0;
    for (int i = 0; i < reg->nsensors && n < max; i++) {
        const SensorInfo *s = &reg->sensors[i];
        if (!kind_is(s, kind) || !sensor_available(s)) continue;
        if (out != NULL && zone && *zone && strcasecmp(s->zone, zone) != 0)
            continue;
        if (out) out[n] = s;
        n++;
    }
    return n;
}

static const SensorInfo *find_root(const SensorRegistry *reg,
                                   const SentinelEscalation *esc) {
    if (!reg || !esc) return NULL;
    for (int i = 0; i < esc->window_count; i++) {
        if (!strcmp(esc->window[i].event_id, esc->root_event_id)) {
            int idx = sensor_find(reg, esc->window[i].sensor_id);
            if (idx >= 0) return &reg->sensors[idx];
        }
    }
    if (esc->window_count > 0) {
        int idx = sensor_find(reg, esc->window[0].sensor_id);
        if (idx >= 0) return &reg->sensors[idx];
    }
    return NULL;
}

static int ev_mentions_person(const SensorEvent *ev) {
    return ev && (kl_ci_contains(ev->type, "person") ||
                  kl_ci_contains(ev->type, "face") ||
                  kl_ci_contains(ev->type, "presence") ||
                  kl_ci_contains(ev->type, "human"));
}

static int ev_confident(const SensorEvent *ev, float threshold) {
    return ev && isfinite(ev->confidence) && ev->confidence >= threshold;
}

static int detect_user_window(const SensorRegistry *reg,
                              const SentinelEscalation *esc,
                              const DeliberatorPolicy *policy,
                              DeliberatorDecision *out) {
    for (int i = 0; i < esc->window_count; i++) {
        const SensorEvent *ev = &esc->window[i];
        if (!ev_mentions_person(ev) || !ev_confident(ev, policy->user_confidence))
            continue;
        const SensorInfo *s = NULL;
        int idx = sensor_find(reg, ev->sensor_id);
        if (idx >= 0) s = &reg->sensors[idx];
        if (s && sensor_is_muted(s, ev->zone)) continue;
        if (s && kind_is(s, "speaker")) continue;
        if (policy->owner_name[0] && policy->require_owner_match &&
            !kl_ci_contains(ev->detail, policy->owner_name))
            continue;
        out->user_found = 1;
        out->user_source = DELIB_USER_WINDOW;
        out->user_zone[0] = 0;
        if (ev->zone[0])
            snprintf(out->user_zone, sizeof out->user_zone, "%s", ev->zone);
        else if (s)
            snprintf(out->user_zone, sizeof out->user_zone, "%s", s->zone);
        snprintf(out->user_name, sizeof out->user_name, "%s",
                 policy->owner_name[0] ? policy->owner_name : "person");
        return 1;
    }
    return 0;
}

static int detect_user_presence(const PresenceSnapshot *ps, long long now,
                                const DeliberatorPolicy *policy,
                                const char *root_zone,
                                DeliberatorDecision *out) {
    if (!ps) return 0;
    int owner_only = policy->owner_name[0] && policy->require_owner_match;
    for (int i = 0; i < ps->nfaces; i++) {
        const PresenceFace *f = &ps->faces[i];
        if (!f->known && !f->name[0] && !f->track) continue;
        if (owner_only &&
            (!f->name[0] || strcasecmp(f->name, policy->owner_name) != 0))
            continue;
        out->user_found = 1;
        out->user_source = DELIB_USER_PRESENCE;
        snprintf(out->user_name, sizeof out->user_name, "%s",
                 f->name[0] ? f->name : (policy->owner_name[0]
                                             ? policy->owner_name
                                             : "person"));
        snprintf(out->user_zone, sizeof out->user_zone, "%s", root_zone);
        return 1;
    }
    const PresenceVoice *v = &ps->voice;
    if (v->speaking && v->identified && v->updated_ms > 0 &&
        now - v->updated_ms <= PRESENCE_VOICE_FRESH_MS) {
        if (!owner_only || !strcasecmp(v->name, policy->owner_name)) {
            out->user_found = 1;
            out->user_source = DELIB_USER_PRESENCE;
            snprintf(out->user_name, sizeof out->user_name, "%s",
                     v->name[0] ? v->name
                                : (policy->owner_name[0]
                                       ? policy->owner_name
                                       : "person"));
            snprintf(out->user_zone, sizeof out->user_zone, "%s", root_zone);
            return 1;
        }
    }
    return 0;
}

int deliberator_decide_ex(const SensorRegistry *reg,
                          const SentinelEscalation *esc,
                          const PresenceSnapshot *presence, long long now_ms,
                          const DeliberatorPolicy *policy,
                          DeliberatorModelFn model, void *model_ctx,
                          DeliberatorDecision *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) {
        if (err) snprintf(err, cap, "deliberator: decision required");
        return -1;
    }
    memset(out, 0, sizeof *out);
    if (!reg || !esc || !esc->category[0]) {
        if (err) snprintf(err, cap, "invalid deliberator arguments");
        return -1;
    }
    DeliberatorPolicy p;
    if (policy) p = *policy;
    else deliberator_policy_default(&p);
    normalize_policy(&p);

    long long now = now_ms > 0 ? now_ms : kl_real_ms();
    snprintf(out->escalation_id, sizeof out->escalation_id, "%s",
             esc->escalation_id);
    snprintf(out->category, sizeof out->category, "%s", esc->category);
    out->severity = esc->severity;
    out->notify = 1;

    const SensorInfo *root = find_root(reg, esc);
    const char *root_zone = root ? root->zone : "";

    if (!detect_user_window(reg, esc, &p, out))
        (void)detect_user_presence(presence, now, &p, root_zone, out);
    if (out->user_found && !out->user_zone[0] && root_zone[0])
        snprintf(out->user_zone, sizeof out->user_zone, "%s", root_zone);

    // Message text: concise deterministic summary for TTS and contacts.
    snprintf(out->message, sizeof out->message, "[%s] %s in %s: %s",
             out->severity >= 2 ? "critical"
                                : (out->severity == 1 ? "warning" : "info"),
             out->category[0] ? out->category : "event",
             out->user_zone[0] ? out->user_zone
                               : (root_zone[0] ? root_zone : "unknown zone"),
             esc->reason[0] ? esc->reason : "sensor escalation");

    if (out->user_found) {
        const SensorInfo *sp =
            nearest_device(reg, "speaker", out->user_zone);
        if (sp) {
            out->speaker_scope = DELIB_SPEAK_NEAREST;
            snprintf(out->speaker, sizeof out->speaker, "%s", sp->alias);
            snprintf(out->speakers[out->nspeakers],
                     sizeof out->speakers[0], "%s", sp->alias);
            if (out->nspeakers < DELIBERATOR_SPEAKERS_MAX) out->nspeakers++;
        } else {
            const SensorInfo *all[DELIBERATOR_SPEAKERS_MAX];
            int n = device_exact_zone(reg, "speaker", NULL, all,
                                      DELIBERATOR_SPEAKERS_MAX);
            for (int i = 0; i < n; i++) {
                out->speaker_scope = DELIB_SPEAK_ALL;
                snprintf(out->speakers[out->nspeakers],
                         sizeof out->speakers[0], "%s", all[i]->alias);
                out->nspeakers++;
            }
        }
        const SensorInfo *mic =
            nearest_device(reg, "mic", out->user_zone);
        if (mic) {
            out->mic_capture = 1;
            out->mic_seconds = p.mic_capture_sec;
            snprintf(out->mic, sizeof out->mic, "%s", mic->alias);
            snprintf(out->mic_zone, sizeof out->mic_zone, "%s", mic->zone);
        }
    } else {
        const SensorInfo *all[DELIBERATOR_SPEAKERS_MAX];
        int n = device_exact_zone(reg, "speaker", NULL, all,
                                  DELIBERATOR_SPEAKERS_MAX);
        for (int i = 0; i < n; i++) {
            out->speaker_scope = DELIB_SPEAK_ALL;
            snprintf(out->speakers[out->nspeakers], sizeof out->speakers[0],
                     "%s", all[i]->alias);
            out->nspeakers++;
        }
        out->contact_call = 1;
        out->contact_message = 1;
        snprintf(out->contact_target, sizeof out->contact_target, "%s",
                 p.contact_target);
    }

    if (model) {
        DeliberatorModelAdvice adv;
        memset(&adv, 0, sizeof adv);
        adv.notify = -1;
        if (model(reg, esc, presence, out, model_ctx, &adv) == 0) {
            char msg[DELIBERATOR_MESSAGE_MAX];
            sanitize_model_message(adv.message, msg, sizeof msg);
            int idx = sentinel_category_index(out->category);
            const SentinelCategoryDef *def =
                idx >= 0 ? sentinel_category_def(idx) : NULL;
            int safety = def && def->safety_critical;
            if (safety) {
                // Safety-critical alerts stay on and keep the deterministic
                // message; the model may only append extra context.
                out->notify = 1;
                if (msg[0] && strcmp(msg, out->message) != 0) {
                    size_t cur = strlen(out->message);
                    if (cur + 2 < sizeof out->message) {
                        snprintf(out->message + cur,
                                 sizeof out->message - cur, " %s", msg);
                        out->model_used = 1;
                    }
                }
            } else {
                int applied = 0;
                if (adv.notify == 0 || adv.notify == 1) {
                    out->notify = adv.notify;
                    applied = 1;
                }
                if (msg[0]) {
                    snprintf(out->message, sizeof out->message, "%s", msg);
                    applied = 1;
                }
                out->model_used = applied;
            }
        }
    }
    return 0;
}

int deliberator_decide(const SensorRegistry *reg,
                       const SentinelEscalation *esc,
                       const PresenceSnapshot *presence, long long now_ms,
                       const DeliberatorPolicy *policy,
                       DeliberatorDecision *out, char *err, size_t cap) {
    return deliberator_decide_ex(reg, esc, presence, now_ms, policy, NULL,
                                 NULL, out, err, cap);
}

int deliberator_execute_ex(const SensorRegistry *reg,
                           const SentinelEscalation *esc,
                           const PresenceSnapshot *presence, long long now_ms,
                           const DeliberatorPolicy *policy,
                           DeliberatorModelFn model, void *model_ctx,
                           const DeliberatorHooks *hooks, void *ctx,
                           DeliberatorDecision *decision,
                           DeliberatorReport *report, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (report) memset(report, 0, sizeof *report);
    if (!decision) {
        if (err) snprintf(err, cap, "deliberator: decision required");
        return -1;
    }
    if (deliberator_decide_ex(reg, esc, presence, now_ms, policy, model,
                              model_ctx, decision, err, cap) != 0)
        return -1;
    if (!decision->notify) return 0;
    if (!hooks) return 0;

    int rc = 0;
    for (int i = 0; i < decision->nspeakers; i++) {
        if (!hooks->speak) break;
        if (hooks->speak(decision->speakers[i], decision->message, ctx) == 0) {
            if (report) report->spoken++;
        } else {
            if (report) {
                report->failures++;
                if (!report->error[0])
                    snprintf(report->error, sizeof report->error,
                             "speaker %s failed", decision->speakers[i]);
            }
            rc = -1;
        }
    }
    if (decision->mic_capture && hooks->capture_mic) {
        if (hooks->capture_mic(decision->mic, decision->mic_seconds, ctx) == 0) {
            if (report) report->mic_started = 1;
        } else {
            if (report) {
                report->failures++;
                if (!report->error[0])
                    snprintf(report->error, sizeof report->error,
                             "microphone %s failed", decision->mic);
            }
            rc = -1;
        }
    }
    if (hooks->notify) {
        if (decision->contact_message &&
            hooks->notify(0, decision->contact_target, decision->message,
                          ctx) == 0) {
            if (report) report->messages++;
        } else if (decision->contact_message) {
            if (report) {
                report->failures++;
                if (!report->error[0])
                    snprintf(report->error, sizeof report->error,
                             "message notification failed");
            }
            rc = -1;
        }
        if (decision->contact_call &&
            hooks->notify(1, decision->contact_target, decision->message,
                          ctx) == 0) {
            if (report) report->calls++;
        } else if (decision->contact_call) {
            if (report) {
                report->failures++;
                if (!report->error[0])
                    snprintf(report->error, sizeof report->error,
                             "call notification failed");
            }
            rc = -1;
        }
    }
    if (rc != 0 && err) snprintf(err, cap, "%s",
                                report && report->error[0]
                                    ? report->error
                                    : "deliberator action failed");
    return rc;
}

int deliberator_execute(const SensorRegistry *reg,
                        const SentinelEscalation *esc,
                        const PresenceSnapshot *presence, long long now_ms,
                        const DeliberatorPolicy *policy,
                        const DeliberatorHooks *hooks, void *ctx,
                        DeliberatorDecision *decision, DeliberatorReport *report,
                        char *err, size_t cap) {
    return deliberator_execute_ex(reg, esc, presence, now_ms, policy, NULL,
                                  NULL, hooks, ctx, decision, report, err, cap);
}

int deliberator_escalation_note(const SensorRegistry *reg,
                                const SentinelEscalation *esc, char *out,
                                size_t cap) {
    if (!out || cap == 0) return -1;
    out[0] = 0;
    if (!reg || !esc || !esc->window_count) return 0;
    KlBuf b;
    memset(&b, 0, sizeof b);
    if (kl_buf_s(&b, "ESCALATION ") != 0) return -1;
    if (kl_buf_s(&b, esc->category[0] ? esc->category : "event") != 0) goto oom;
    char line[128];
    snprintf(line, sizeof line, " sev=%d root=%s events=%d\n", esc->severity,
             esc->root_event_id[0] ? esc->root_event_id : "-",
             esc->window_count);
    if (kl_buf_s(&b, line) != 0) goto oom;
    for (int i = 0; i < esc->window_count; i++) {
        char note[SENSOR_DETAIL_MAX + 192];
        if (sensor_event_prompt_note(reg, &esc->window[i], note,
                                     sizeof note) <= 0)
            continue;
        if (kl_buf_s(&b, "  - ") != 0 || kl_buf_s(&b, note) != 0 ||
            kl_buf_s(&b, "\n") != 0)
            goto oom;
    }
    if ((size_t)b.n >= cap) {
        free(b.p);
        return -1;
    }
    memcpy(out, b.p ? b.p : "", (size_t)b.n + 1);
    free(b.p);
    return b.n > 0 ? 1 : 0;
oom:
    free(b.p);
    return -1;
}
