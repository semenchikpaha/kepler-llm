// event_dispatcher.c — see include/event_dispatcher.h.
#include "event_dispatcher.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISPATCH_PROMPT_BASE \
    "Autonomous event on this device. Investigate using read-only local " \
    "sensors/tools if useful; do not perform destructive or external actions. " \
    "Report briefly what is happening and whether the user should be notified."

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    snprintf(dst, cap, "%s", src);
}

void event_dispatcher_config_default(EventDispatcherConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->agent_enabled = 1;
    cfg->max_steps = 4;
    cfg->max_substeps = 8;
    cfg->max_model_requests = 4;
    cfg->max_tool_calls = 6;
    cfg->max_ms = 120000;
    cfg->cooldown_ms = 30000;
}

static int env_disabled(const char *v) {
    if (!v || !*v) return 0;
    return !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") ||
           !strcmp(v, "no") || !strcmp(v, "none") || !strcmp(v, "disabled");
}

int event_dispatcher_config_from_env(EventDispatcherConfig *cfg) {
    if (!cfg) event_dispatcher_config_default(cfg);
    const char *v = getenv("KEPLER_DAEMON_AGENT_TASKS");
    if (env_disabled(v)) cfg->agent_enabled = 0;
    const char *steps = getenv("KEPLER_DAEMON_AGENT_STEPS");
    if (steps && *steps) {
        char *end = NULL;
        long n = strtol(steps, &end, 10);
        if (end && end != steps && !*end && n >= 1 && n <= 8)
            cfg->max_steps = (int)n;
    }
    return cfg->agent_enabled ? 0 : 1;
}

void event_dispatcher_init(EventDispatcher *d, const EventDispatcherConfig *cfg,
                           const EventDispatcherOps *ops, void *ops_ctx) {
    if (!d) return;
    memset(d, 0, sizeof *d);
    if (cfg) d->cfg = *cfg;
    else event_dispatcher_config_default(&d->cfg);
    if (ops) d->ops = *ops;
    d->ops_ctx = ops_ctx;
}

void event_dispatcher_reset(EventDispatcher *d) {
    if (!d) return;
    d->ncooldown = 0;
    d->seq = 0;
    memset(d->cooldown, 0, sizeof d->cooldown);
}

const char *event_class_name(EventClass c) {
    switch (c) {
    case EVENT_CLASS_QUESTION: return "question";
    case EVENT_CLASS_COMMAND: return "command";
    case EVENT_CLASS_REMINDER: return "reminder";
    case EVENT_CLASS_DANGER: return "danger";
    case EVENT_CLASS_CAMERA: return "camera";
    case EVENT_CLASS_BACKGROUND: return "background";
    case EVENT_CLASS_REMOTE: return "remote";
    }
    return "unknown";
}

const char *dispatch_action_name(DispatchAction a) {
    switch (a) {
    case DISPATCH_DROP: return "drop";
    case DISPATCH_FAST_RECORD: return "fast_record";
    case DISPATCH_FAST_NOTIFY: return "fast_notify";
    case DISPATCH_FAST_SAFETY: return "fast_safety";
    case DISPATCH_FAST_STOP: return "fast_stop";
    case DISPATCH_AGENT: return "agent";
    case DISPATCH_CONFIRM: return "confirm";
    }
    return "unknown";
}

const char *dispatch_risk_name(DispatchRisk r) {
    switch (r) {
    case DISPATCH_RISK_READ: return "read";
    case DISPATCH_RISK_WRITE: return "write";
    case DISPATCH_RISK_REMOTE: return "remote";
    }
    return "unknown";
}

static int lower_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static int ci_has(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) ==
                   tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static const char *skip_ws(const char *s) {
    if (!s) return "";
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    return s;
}

static int has_any(const char *s, const char *const *keys, int nkeys) {
    for (int i = 0; i < nkeys; i++)
        if (ci_has(s, keys[i])) return 1;
    return 0;
}

static int is_safety_event(const DispatchEvent *ev) {
    if (ev->safety_critical) return 1;
    static const char *const keys[] = {
        "smoke", "fire", "flame", "water", "leak", "flood", "fall",
        "intrusion", "intruder", "forced", "break_in", "unknown_person"
    };
    return has_any(ev->type, keys, (int)(sizeof keys / sizeof keys[0]));
}

static int is_stop_command(const DispatchEvent *ev) {
    if (ev->type) {
        static const char *const types[] = {
            "stop", "quiet", "mute", "silence", "hush", "quieter"
        };
        for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
            if (lower_eq(ev->type, types[i])) return 1;
    }
    const char *t = skip_ws(ev->text);
    static const char *const words[] = {
        "stop", "quiet", "mute", "hush", "silence", "quieter",
        "стоп", "тише", "тихо", "замолчи", "молчи",
        "Стоп", "Тише", "Тихо", "Замолчи", "Молчи",
        "СТОП", "ТИШЕ", "ТИХО", "ЗАМОЛЧИ", "МОЛЧИ"
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        size_t n = strlen(words[i]);
        if (strlen(t) < n) continue;
        int ok = 1;
        for (size_t k = 0; k < n; k++)
            if (tolower((unsigned char)t[k]) !=
                (unsigned char)words[i][k]) { ok = 0; break; }
        if (ok) return 1;
    }
    return 0;
}

static int is_camera_type(const char *type) {
    static const char *const keys[] = {
        "person", "face", "motion", "camera", "door", "window", "presence",
        "track"
    };
    return has_any(type, keys, (int)(sizeof keys / sizeof keys[0]));
}

static int is_investigate_sensor(const char *type) {
    static const char *const keys[] = {
        "sound", "anomaly", "glass", "cry", "scream", "bang", "alarm", "noise"
    };
    return has_any(type, keys, (int)(sizeof keys / sizeof keys[0]));
}

static void set_budget(DispatchBudget *b, const EventDispatcherConfig *c) {
    b->max_steps = c->max_steps > 0 ? c->max_steps : 1;
    b->max_substeps = c->max_substeps > 0 ? c->max_substeps : b->max_steps;
    b->max_model_requests = c->max_model_requests > 0 ? c->max_model_requests
                                                       : b->max_steps;
    b->max_tool_calls = c->max_tool_calls > 0 ? c->max_tool_calls
                                             : b->max_steps;
    b->max_ms = c->max_ms > 0 ? c->max_ms : 60000;
}

int event_dispatcher_plan(const EventDispatcher *d, const DispatchEvent *ev,
                          DispatchPlan *plan, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!d || !ev || !plan) {
        if (err && cap) snprintf(err, cap, "dispatcher: invalid arguments");
        return -1;
    }
    memset(plan, 0, sizeof *plan);
    const EventDispatcherConfig *c = &d->cfg;
    plan->agent_enabled = c->agent_enabled;
    set_budget(&plan->budget, c);
    const char *type = ev->type ? ev->type : "";
    const char *text = ev->text ? ev->text : "";

    if (is_safety_event(ev)) {
        plan->cls = EVENT_CLASS_DANGER;
        plan->action = DISPATCH_FAST_SAFETY;
        plan->risk = DISPATCH_RISK_WRITE;
        copy_str(plan->reason, sizeof plan->reason,
                 "safety category handled deterministically");
        return 0;
    }
    if (is_stop_command(ev)) {
        plan->cls = EVENT_CLASS_COMMAND;
        plan->action = DISPATCH_FAST_STOP;
        plan->risk = DISPATCH_RISK_READ;
        copy_str(plan->reason, sizeof plan->reason, "stop/quieter command");
        return 0;
    }
    if (ev->source == EVENT_SRC_REMOTE) {
        plan->cls = EVENT_CLASS_REMOTE;
        plan->action = DISPATCH_CONFIRM;
        plan->risk = DISPATCH_RISK_REMOTE;
        plan->requires_confirmation = 1;
        copy_str(plan->reason, sizeof plan->reason,
                 "remote action requires confirmation");
        return 0;
    }
    if (ev->source == EVENT_SRC_REMINDER) {
        plan->cls = EVENT_CLASS_REMINDER;
        plan->action = DISPATCH_FAST_NOTIFY;
        plan->risk = DISPATCH_RISK_READ;
        copy_str(plan->reason, sizeof plan->reason,
                 "reminder delivered on the fast path");
        return 0;
    }
    if (ev->source == EVENT_SRC_CAMERA ||
        (ev->source == EVENT_SRC_SENSOR && is_camera_type(type))) {
        plan->cls = EVENT_CLASS_CAMERA;
        plan->action = DISPATCH_FAST_RECORD;
        plan->risk = DISPATCH_RISK_READ;
        copy_str(plan->reason, sizeof plan->reason,
                 "camera/presence observation recorded");
        return 0;
    }
    if (ev->source == EVENT_SRC_SENSOR && !is_investigate_sensor(type)) {
        plan->cls = EVENT_CLASS_BACKGROUND;
        plan->action = DISPATCH_FAST_RECORD;
        plan->risk = DISPATCH_RISK_READ;
        copy_str(plan->reason, sizeof plan->reason,
                 "ordinary sensor observation recorded");
        return 0;
    }

    if (ev->source == EVENT_SRC_USER) plan->cls = EVENT_CLASS_QUESTION;
    else if (ev->source == EVENT_SRC_QUEUE) plan->cls = EVENT_CLASS_BACKGROUND;
    else plan->cls = EVENT_CLASS_BACKGROUND;
    plan->risk = DISPATCH_RISK_READ;
    if (!c->agent_enabled) {
        plan->action = DISPATCH_FAST_RECORD;
        copy_str(plan->reason, sizeof plan->reason,
                 "agent tasks disabled; event recorded");
        return 0;
    }
    plan->action = DISPATCH_AGENT;
    if (ev->source == EVENT_SRC_SENSOR)
        copy_str(plan->reason, sizeof plan->reason,
                 "ambiguous sensor event queued for bounded investigation");
    else
        copy_str(plan->reason, sizeof plan->reason,
                 "event queued as a bounded agent task");
    (void)text;
    return 0;
}

static void sanitize_line(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    size_t o = 0;
    if (src) {
        for (const unsigned char *p = (const unsigned char *)src;
             *p && o + 1 < cap; p++) {
            unsigned char ch = *p;
            if (ch == '\n' || ch == '\t') ch = ' ';
            else if (ch < 0x20 || ch == 0x7f) ch = ' ';
            dst[o++] = (char)ch;
        }
    }
    dst[o] = 0;
}

int event_dispatcher_build_prompt(const DispatchEvent *ev,
                                  const DispatchPlan *plan, char *out,
                                  size_t cap) {
    if (!ev || !plan || !out || cap == 0) return -1;
    char text[512], zone[96], sensor[96], type[96];
    sanitize_line(text, sizeof text, ev->text);
    sanitize_line(zone, sizeof zone, ev->zone);
    sanitize_line(sensor, sizeof sensor, ev->sensor_id);
    sanitize_line(type, sizeof type, ev->type);
    const char *src = "sensor";
    switch (ev->source) {
    case EVENT_SRC_SENSOR: src = "sensor"; break;
    case EVENT_SRC_CAMERA: src = "camera"; break;
    case EVENT_SRC_REMINDER: src = "reminder"; break;
    case EVENT_SRC_QUEUE: src = "queue"; break;
    case EVENT_SRC_USER: src = "user"; break;
    case EVENT_SRC_REMOTE: src = "remote"; break;
    }
    int n = snprintf(out, cap, "%s\nclass=%s source=%s type=%s", 
                     DISPATCH_PROMPT_BASE, event_class_name(plan->cls), src,
                     type[0] ? type : "unknown");
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;
    if (sensor[0]) {
        int w = snprintf(out + off, cap - off, " sensor=%s", sensor);
        if (w < 0 || (size_t)w >= cap - off) return -1;
        off += (size_t)w;
    }
    if (zone[0]) {
        int w = snprintf(out + off, cap - off, " zone=%s", zone);
        if (w < 0 || (size_t)w >= cap - off) return -1;
        off += (size_t)w;
    }
    if (text[0]) {
        int w = snprintf(out + off, cap - off, " detail=%s", text);
        if (w < 0 || (size_t)w >= cap - off) return -1;
        off += (size_t)w;
    }
    int m = snprintf(out + off, cap - off,
                     "\nBudget: steps=%d model_requests=%d max_ms=%lld.",
                     plan->budget.max_steps, plan->budget.max_model_requests,
                     plan->budget.max_ms);
    if (m < 0 || (size_t)m >= cap - off) return -1;
    return (int)(off + (size_t)m);
}

static unsigned long long fnv1a(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void cooldown_key(char *out, size_t cap, const DispatchEvent *ev,
                         const DispatchPlan *plan) {
    snprintf(out, cap, "%d:%d:%s:%s", (int)ev->source, (int)plan->cls,
             ev->type ? ev->type : "", ev->zone ? ev->zone : "");
}

static int cooldown_active(const EventDispatcher *d, const char *key,
                           long long now_ms) {
    if (d->cfg.cooldown_ms <= 0) return 0;
    for (int i = 0; i < d->ncooldown; i++)
        if (!strcmp(d->cooldown[i].key, key) &&
            now_ms >= d->cooldown[i].last_ms &&
            now_ms - d->cooldown[i].last_ms < d->cfg.cooldown_ms)
            return 1;
    return 0;
}

static void cooldown_mark(EventDispatcher *d, const char *key,
                          long long now_ms) {
    for (int i = 0; i < d->ncooldown; i++) {
        if (!strcmp(d->cooldown[i].key, key)) {
            d->cooldown[i].last_ms = now_ms;
            return;
        }
    }
    if (d->ncooldown < EVENT_DISPATCH_COOLDOWN_SLOTS) {
        snprintf(d->cooldown[d->ncooldown].key,
                 sizeof d->cooldown[0].key, "%s", key);
        d->cooldown[d->ncooldown].last_ms = now_ms;
        d->ncooldown++;
        return;
    }
    // Evict the oldest entry.
    int oldest = 0;
    for (int i = 1; i < d->ncooldown; i++)
        if (d->cooldown[i].last_ms < d->cooldown[oldest].last_ms)
            oldest = i;
    snprintf(d->cooldown[oldest].key, sizeof d->cooldown[0].key, "%s", key);
    d->cooldown[oldest].last_ms = now_ms;
}

int event_dispatcher_dispatch(EventDispatcher *d, const DispatchEvent *ev,
                              long long now_ms, DispatchResult *res, char *err,
                              size_t cap) {
    if (err && cap) err[0] = 0;
    if (res) memset(res, 0, sizeof *res);
    if (!d || !ev || !res) {
        if (err && cap) snprintf(err, cap, "dispatcher: invalid arguments");
        return -1;
    }
    DispatchPlan plan;
    if (event_dispatcher_plan(d, ev, &plan, err, cap) != 0) return -1;
    res->plan = plan;

    if (plan.action == DISPATCH_AGENT) {
        char key[EVENT_DISPATCH_TASK_KEY_MAX];
        cooldown_key(key, sizeof key, ev, &plan);
        if (cooldown_active(d, key, now_ms)) {
            res->suppressed = 1;
            copy_str(res->plan.reason, sizeof res->plan.reason,
                     "duplicate event suppressed by cooldown");
            return 0;
        }
        char prompt[EVENT_DISPATCH_PROMPT_MAX];
        if (event_dispatcher_build_prompt(ev, &plan, prompt, sizeof prompt) < 0) {
            if (err && cap) snprintf(err, cap, "dispatcher: prompt failed");
            return -1;
        }
        char seed[EVENT_DISPATCH_PROMPT_MAX + 64];
        snprintf(seed, sizeof seed, "%s|%lld|%llu", prompt, now_ms, ++d->seq);
        snprintf(res->task_id, sizeof res->task_id, "disp-%016llx",
                 fnv1a(seed));
        if (!d->ops.enqueue_agent) {
            if (err && cap)
                snprintf(err, cap, "dispatcher: agent enqueue unavailable");
            return -1;
        }
        long long qid = 0;
        if (d->ops.enqueue_agent(d->ops_ctx, res->task_id, prompt,
                                 &plan.budget, &qid, err, cap) != 0)
            return -1;
        res->queue_id = qid;
        cooldown_mark(d, key, now_ms);
        return 0;
    }

    if (plan.action == DISPATCH_FAST_RECORD ||
        plan.action == DISPATCH_FAST_NOTIFY ||
        plan.action == DISPATCH_FAST_SAFETY ||
        plan.action == DISPATCH_FAST_STOP) {
        if (d->ops.on_fast_path) {
            if (d->ops.on_fast_path(d->ops_ctx, &plan, ev) != 0) {
                if (err && cap)
                    snprintf(err, cap, "dispatcher: fast-path action failed");
                return -1;
            }
            res->fast_invoked = 1;
        }
    }
    return 0;
}

int event_dispatcher_autonomous_policy(const char **out, int max) {
    static const char *const rules[] = {
        "view_camera * allow",
        "run_command * deny",
        "run_subagent * deny",
        "write_file * deny",
        "edit_file * deny",
        "write_doc * deny",
        "write_report * deny",
        "browser_action * deny",
        "desktop_* * deny",
        "remote_* * deny",
        "queue_add * deny",
        "queue_cancel * deny",
        "queue_clear * deny",
        "queue_run * deny",
        "schedule_add * deny",
        "schedule_cancel * deny",
        "memory_forget * deny",
        "person_forget * deny"
    };
    int n = (int)(sizeof rules / sizeof rules[0]);
    if (!out || max <= 0) return 0;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = rules[i];
    return n;
}
