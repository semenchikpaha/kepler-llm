// sensor_model.c — see include/sensor_model.h.
#include "sensor_model.h"

#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_sentinel_sys =
    "You are the local sentinel model for a home sensor pipeline. Triage one "
    "detector event. Reply with exactly one JSON object and nothing else: "
    "{\"action\":\"drop\"|\"record\"|\"escalate\",\"reason\":\"short factual "
    "reason\"}. Use drop only for noise or false alarms, record for routine "
    "observations, escalate for anything needing verification or attention.";

static const char *const k_deliberator_sys =
    "You are the local deliberator model for a home safety system. Review the "
    "sentinel escalation and decide whether to notify and what to say. Reply "
    "with exactly one JSON object and nothing else: "
    "{\"notify\":true|false,\"message\":\"short clear message for the "
    "resident\"}. Never suppress a fire, smoke, water, fall or intrusion alert.";

static int env_off(const char *v) {
    return v && (!strcasecmp(v, "0") || !strcasecmp(v, "off") ||
                 !strcasecmp(v, "false") || !strcasecmp(v, "no") ||
                 !strcasecmp(v, "none") || !strcasecmp(v, "disabled"));
}

static int has_ctl(const char *s) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return 1;
    return 0;
}

// Pick a specific env value, falling back to a shared one only when the
// specific variable is unset/empty. An explicit "off" disables the advisor.
static int model_from_env(const char *specific, const char *shared,
                          int *configured, char *out, size_t cap) {
    const char *v = getenv(specific);
    if (!v || !*v) v = getenv(shared);
    *configured = 0;
    out[0] = 0;
    if (!v || !*v || env_off(v)) return 0;
    size_t n = strlen(v);
    if (n >= cap || has_ctl(v)) return 0;
    memcpy(out, v, n + 1);
    *configured = 1;
    return 1;
}

static int env_timeout(const char *name, int def) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end = NULL;
    errno = 0;
    long x = strtol(v, &end, 10);
    if (errno || end == v || *end || x < 1 || x > 600) return def;
    return (int)x;
}

static void resolve_chat_bin(char *out, size_t cap) {
    const char *env = getenv("KEPLER_CHAT_BIN");
    if (env && *env && strlen(env) < cap && !has_ctl(env)) {
        snprintf(out, cap, "%s", env);
        return;
    }
    char cand[1024];
    if (kl_platform_sibling_path("chat", cand, sizeof cand) == 0 &&
        kl_path_find_exe(cand, NULL, 0) == 0) {
        snprintf(out, cap, "%s", cand);
        return;
    }
    snprintf(out, cap, "%s", "chat");
}

int sensor_model_init(SensorModel *m) {
    if (!m) return 0;
    memset(m, 0, sizeof *m);
    m->sentinel_timeout_sec =
        env_timeout("KEPLER_SENTINEL_MODEL_TIMEOUT", 15);
    m->deliberator_timeout_sec =
        env_timeout("KEPLER_DELIBERATOR_MODEL_TIMEOUT", 60);
    model_from_env("KEPLER_SENTINEL_MODEL", "KEPLER_SENSOR_MODEL",
                   &m->sentinel_configured, m->sentinel_model,
                   sizeof m->sentinel_model);
    model_from_env("KEPLER_DELIBERATOR_MODEL", "KEPLER_SENSOR_MODEL",
                   &m->deliberator_configured, m->deliberator_model,
                   sizeof m->deliberator_model);
    resolve_chat_bin(m->chat_bin, sizeof m->chat_bin);
    return m->sentinel_configured + m->deliberator_configured;
}

static void sanitize_text(const char *in, char *out, size_t cap) {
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
            if (have < need) n--;
        }
        out[n] = 0;
    }
}

// Extract the chat --format json envelope's "answer" string. A bare advice
// object is accepted as-is, and non-JSON output is returned trimmed so the
// parser below can reject it cleanly. Returns malloc'd text or NULL.
static char *extract_answer(const char *out, char **doc_err) {
    *doc_err = NULL;
    if (!out) return NULL;
    const char *p = out, *end = out + strlen(out);
    while (p < end && isspace((unsigned char)*p)) p++;
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (p >= end) return NULL;
    if (*p == '{') {
        const char *e2 = NULL;
        if (kl_json_skip(p, end, &e2, 0) == 0 && e2 == end) {
            KlJsonCur obj = { p, end }, v;
            if (kl_json_member(obj, "error", &v)) {
                kl_json_ws(&v);
                if (v.p < v.e && *v.p == '"') {
                    char *e = kl_json_str(&v);
                    if (e && *e) *doc_err = e;
                    else free(e);
                }
            }
            if (kl_json_member(obj, "answer", &v)) {
                kl_json_ws(&v);
                if (v.p < v.e && *v.p == '"') {
                    char *a = kl_json_str(&v);
                    if (a) return a;
                }
            }
            if (kl_json_member(obj, "action", &v) ||
                kl_json_member(obj, "notify", &v)) {
                size_t n = (size_t)(end - p);
                char *a = malloc(n + 1);
                if (a) {
                    memcpy(a, p, n);
                    a[n] = 0;
                }
                return a;
            }
            return NULL;
        }
    }
    size_t n = (size_t)(end - p);
    char *a = malloc(n + 1);
    if (!a) return NULL;
    memcpy(a, p, n);
    a[n] = 0;
    return a;
}

// Run the chat CLI headlessly and return the answer text. All failures are
// reported through err and return NULL so callers fall back.
static char *model_ask(const SensorModel *m, const char *model,
                       int timeout_sec, const char *sys_prompt,
                       const char *user_prompt, int max_tokens,
                       char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!m || !model || !*model || !user_prompt) {
        if (err && errcap) snprintf(err, errcap, "model is not configured");
        return NULL;
    }
    if (timeout_sec < 1) timeout_sec = 15;
    if (timeout_sec > 600) timeout_sec = 600;
    char nbuf[16];
    snprintf(nbuf, sizeof nbuf, "%d", max_tokens > 0 ? max_tokens : 128);
    const char *argv[16];
    int n = 0;
    argv[n++] = m->chat_bin[0] ? m->chat_bin : "chat";
    argv[n++] = "--mode";
    argv[n++] = "chat";
    argv[n++] = "--format";
    argv[n++] = "json";
    argv[n++] = "--model";
    argv[n++] = model;
    argv[n++] = "--sys";
    argv[n++] = sys_prompt;
    argv[n++] = "--greedy";
    argv[n++] = "-n";
    argv[n++] = nbuf;
    argv[n++] = "-p";
    argv[n++] = user_prompt;
    argv[n] = NULL;

    KlProcessSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.argv = argv;
    spec.timeout_ms = timeout_sec * 1000;
    spec.max_output = 128u * 1024u;
    spec.discard_stderr = 1;
    KlProcessResult res;
    memset(&res, 0, sizeof res);
    char perr[256] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        if (err && errcap)
            snprintf(err, errcap, "model invocation failed: %s",
                     perr[0] ? perr : "unknown error");
        return NULL;
    }
    char *doc_err = NULL;
    char *answer = extract_answer(res.out, &doc_err);
    if (res.timed_out) {
        if (err && errcap)
            snprintf(err, errcap, "model timed out after %ds", timeout_sec);
        free(answer);
        free(doc_err);
        kl_process_result_free(&res);
        return NULL;
    }
    if (res.exit_code != 0 || (doc_err && *doc_err)) {
        if (err && errcap) {
            if (doc_err && *doc_err)
                snprintf(err, errcap, "%s", doc_err);
            else
                snprintf(err, errcap, "model exited with status %d",
                         res.exit_code);
        }
        free(answer);
        free(doc_err);
        kl_process_result_free(&res);
        return NULL;
    }
    if (!answer) {
        if (err && errcap) snprintf(err, errcap, "model returned no answer");
        free(doc_err);
        kl_process_result_free(&res);
        return NULL;
    }
    free(doc_err);
    kl_process_result_free(&res);
    return answer;
}

static int inner_object(const char *answer, const char **start,
                        const char **end) {
    if (!answer) return -1;
    const char *p = answer, *e = answer + strlen(answer);
    while (p < e && isspace((unsigned char)*p)) p++;
    while (e > p && isspace((unsigned char)e[-1])) e--;
    if (e - p >= 3 && !strncmp(p, "```", 3)) {
        p += 3;
        while (p < e && *p != '\n' && *p != '\r') p++;
        while (p < e && isspace((unsigned char)*p)) p++;
        while (e > p && isspace((unsigned char)e[-1])) e--;
        if (e - p >= 3 && !strncmp(e - 3, "```", 3)) e -= 3;
        while (e > p && isspace((unsigned char)e[-1])) e--;
    }
    if (p >= e) return -1;
    if (*p != '{') {
        const char *b = memchr(p, '{', (size_t)(e - p));
        if (!b) return -1;
        const char *last = NULL;
        for (const char *q = b; q < e; q++)
            if (*q == '}') last = q;
        if (!last) return -1;
        p = b;
        e = last + 1;
    }
    const char *e2 = NULL;
    if (kl_json_skip(p, e, &e2, 0) != 0 || e2 != e) return -1;
    *start = p;
    *end = e;
    return 0;
}

static int json_bool_strict(KlJsonCur v, int *out) {
    kl_json_ws(&v);
    while (v.e > v.p && isspace((unsigned char)v.e[-1])) v.e--;
    size_t n = (size_t)(v.e - v.p);
    if (n == 4 && !memcmp(v.p, "true", 4)) {
        *out = 1;
        return 0;
    }
    if (n == 5 && !memcmp(v.p, "false", 5)) {
        *out = 0;
        return 0;
    }
    return -1;
}

int sensor_model_sentinel_advice(const SensorEvent *candidate,
                                 const SentinelPolicy *policy,
                                 const SentinelResult *base, void *ctx,
                                 SentinelModelAdvice *advice) {
    SensorModel *m = (SensorModel *)ctx;
    if (!m || !m->sentinel_configured || !candidate || !advice || !base)
        return -1;
    if (base->model_used) return -1;
    (void)policy;
    char detail[512];
    sanitize_text(candidate->detail, detail, sizeof detail);
    KlBuf prompt = {0};
    if (kl_buf_addf(&prompt,
                    "Sensor event:\n"
                    "- sensor_id: %s\n"
                    "- modality: %s\n"
                    "- type: %s\n"
                    "- category: %s\n"
                    "- severity: %d\n"
                    "- zone: %s\n"
                    "- confidence: %.2f\n"
                    "- detail: %s\n"
                    "- deterministic_action: %s\n",
                    candidate->sensor_id, candidate->modality,
                    candidate->type, base->category, base->severity,
                    candidate->zone, (double)candidate->confidence, detail,
                    sentinel_action_name(base->action)) != 0) {
        kl_buf_free(&prompt);
        return -1;
    }
    char err[256] = "";
    char *answer = model_ask(m, m->sentinel_model, m->sentinel_timeout_sec,
                             k_sentinel_sys, prompt.p ? prompt.p : "",
                             96, err, sizeof err);
    kl_buf_free(&prompt);
    if (!answer) return -1;

    const char *s = NULL, *e = NULL;
    int rc = -1;
    if (inner_object(answer, &s, &e) == 0) {
        KlJsonCur obj = { s, e }, v;
        if (kl_json_member(obj, "action", &v)) {
            kl_json_ws(&v);
            if (v.p < v.e && *v.p == '"') {
                char *act = kl_json_str(&v);
                SentinelAction a;
                if (act && sentinel_action_from_name(act, &a) == 0) {
                    memset(advice, 0, sizeof *advice);
                    advice->action = a;
                    if (kl_json_member(obj, "reason", &v)) {
                        kl_json_ws(&v);
                        if (v.p < v.e && *v.p == '"') {
                            char *reason = kl_json_str(&v);
                            if (reason) {
                                sanitize_text(reason, advice->reason,
                                              sizeof advice->reason);
                                free(reason);
                            }
                        }
                    }
                    rc = 0;
                }
                free(act);
            }
        }
    }
    free(answer);
    return rc;
}

int sensor_model_deliberator_advice(const SensorRegistry *reg,
                                    const SentinelEscalation *esc,
                                    const PresenceSnapshot *presence,
                                    const DeliberatorDecision *base,
                                    void *ctx,
                                    DeliberatorModelAdvice *advice) {
    SensorModel *m = (SensorModel *)ctx;
    if (!m || !m->deliberator_configured || !reg || !esc || !base || !advice)
        return -1;
    char note[8192];
    int nr = deliberator_escalation_note(reg, esc, note, sizeof note);
    if (nr < 0) return -1;
    if (nr == 0) snprintf(note, sizeof note, "(no events)\n");
    KlBuf prompt = {0};
    if (kl_buf_addf(&prompt,
                    "Escalation review:\n"
                    "- category: %s\n"
                    "- severity: %d\n"
                    "- user_found: %s\n"
                    "- user_name: %s\n"
                    "- user_zone: %s\n"
                    "- deterministic_notify: %s\n"
                    "- deterministic_message: %s\n"
                    "- speakers: %d\n"
                    "- mic_capture: %s\n"
                    "- contact_call: %s\n"
                    "- contact_message: %s\n"
                    "- contact_target: %s\n"
                    "\nEvents:\n%s",
                    esc->category, esc->severity,
                    base->user_found ? "yes" : "no",
                    base->user_name[0] ? base->user_name : "-",
                    base->user_zone[0] ? base->user_zone : "-",
                    base->notify ? "yes" : "no", base->message,
                    base->nspeakers, base->mic_capture ? "yes" : "no",
                    base->contact_call ? "yes" : "no",
                    base->contact_message ? "yes" : "no",
                    base->contact_target, note) != 0) {
        kl_buf_free(&prompt);
        return -1;
    }
    (void)presence;
    char err[256] = "";
    char *answer = model_ask(m, m->deliberator_model,
                             m->deliberator_timeout_sec, k_deliberator_sys,
                             prompt.p ? prompt.p : "", 192, err, sizeof err);
    kl_buf_free(&prompt);
    if (!answer) return -1;

    const char *s = NULL, *e = NULL;
    int rc = -1;
    if (inner_object(answer, &s, &e) == 0) {
        KlJsonCur obj = { s, e }, v;
        if (kl_json_member(obj, "notify", &v)) {
            int notify = 0;
            if (json_bool_strict(v, &notify) == 0) {
                memset(advice, 0, sizeof *advice);
                advice->notify = notify;
                int ok = 1;
                if (kl_json_member(obj, "message", &v)) {
                    kl_json_ws(&v);
                    if (v.p < v.e && *v.p == '"') {
                        char *msg = kl_json_str(&v);
                        if (msg) {
                            sanitize_text(msg, advice->message,
                                          sizeof advice->message);
                            free(msg);
                        } else {
                            ok = 0;
                        }
                    } else {
                        ok = 0;
                    }
                }
                if (ok) rc = 0;
            }
        }
    }
    free(answer);
    return rc;
}

int sentinel_evaluate_with_model(const SensorRegistry *reg,
                                 const SensorEvent *candidate,
                                 const SentinelPolicy *policy,
                                 SentinelNeighborProbeFn probe, void *ctx,
                                 const SensorModel *model,
                                 SentinelEscalation *escalation,
                                 SentinelResult *result, char *err,
                                 size_t cap) {
    SentinelModelFn fn = NULL;
    void *mctx = NULL;
    if (model && model->sentinel_configured) {
        fn = sensor_model_sentinel_advice;
        mctx = (void *)model;
    }
    return sentinel_evaluate_ex(reg, candidate, policy, probe, ctx, fn, mctx,
                                escalation, result, err, cap);
}

int deliberator_decide_with_model(const SensorRegistry *reg,
                                  const SentinelEscalation *esc,
                                  const PresenceSnapshot *presence,
                                  long long now_ms,
                                  const DeliberatorPolicy *policy,
                                  const SensorModel *model,
                                  DeliberatorDecision *out, char *err,
                                  size_t cap) {
    DeliberatorModelFn fn = NULL;
    void *mctx = NULL;
    if (model && model->deliberator_configured) {
        fn = sensor_model_deliberator_advice;
        mctx = (void *)model;
    }
    return deliberator_decide_ex(reg, esc, presence, now_ms, policy, fn, mctx,
                                 out, err, cap);
}

int deliberator_execute_with_model(const SensorRegistry *reg,
                                   const SentinelEscalation *esc,
                                   const PresenceSnapshot *presence,
                                   long long now_ms,
                                   const DeliberatorPolicy *policy,
                                   const SensorModel *model,
                                   const DeliberatorHooks *hooks, void *ctx,
                                   DeliberatorDecision *decision,
                                   DeliberatorReport *report, char *err,
                                   size_t cap) {
    DeliberatorModelFn fn = NULL;
    void *mctx = NULL;
    if (model && model->deliberator_configured) {
        fn = sensor_model_deliberator_advice;
        mctx = (void *)model;
    }
    return deliberator_execute_ex(reg, esc, presence, now_ms, policy, fn, mctx,
                                  hooks, ctx, decision, report, err, cap);
}
