// test_sensor_model — model-backed sentinel/deliberator advisors, safety
// invariants and deterministic fallback (callback seams + chat CLI adapter).
#include "deliberator.h"
#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_model.h"
#include "sensor_registry.h"
#include "sentinel.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int put_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(text);
    int ok = fwrite(text, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int make_script(const char *path, const char *body) {
    if (put_text(path, body) != 0) return -1;
    return chmod(path, 0755);
}

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = 0;
    fclose(f);
    return buf;
}

static int add_sensor(SensorRegistry *r, const char *kind, const char *alias,
                      const char *zone, char *err, size_t cap) {
    SensorInfo s = {0};
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    return sensor_add(r, &s, err, cap);
}

static int find_event(const SensorEvent *evs, int n, const char *event_id) {
    for (int i = 0; i < n; i++)
        if (!strcmp(evs[i].event_id, event_id)) return 1;
    return 0;
}

static void make_event(const SensorRegistry *reg, int idx, const char *mod,
                       const char *type, float conf, long long wall,
                       const char *detail, SensorEvent *out) {
    sensor_event_init(out, &reg->sensors[idx], mod, type, conf);
    out->wall_ms = wall;
    out->mono_ms = wall;
    if (detail) snprintf(out->detail, sizeof out->detail, "%s", detail);
}

typedef struct {
    int calls;
    int ret;
    int action;
    const char *reason;
} SAdv;

static int s_advice(const SensorEvent *candidate, const SentinelPolicy *policy,
                    const SentinelResult *base, void *ctx,
                    SentinelModelAdvice *advice) {
    SAdv *a = (SAdv *)ctx;
    (void)candidate;
    (void)policy;
    (void)base;
    a->calls++;
    if (a->ret != 0) return a->ret;
    advice->action = (SentinelAction)a->action;
    snprintf(advice->reason, sizeof advice->reason, "%s",
             a->reason ? a->reason : "");
    return 0;
}

typedef struct {
    int calls;
    int ret;
    int notify;
    const char *message;
} DAdv;

static int d_advice(const SensorRegistry *reg, const SentinelEscalation *esc,
                    const PresenceSnapshot *presence,
                    const DeliberatorDecision *base, void *ctx,
                    DeliberatorModelAdvice *advice) {
    DAdv *a = (DAdv *)ctx;
    (void)reg;
    (void)esc;
    (void)presence;
    (void)base;
    a->calls++;
    if (a->ret != 0) return a->ret;
    advice->notify = a->notify;
    snprintf(advice->message, sizeof advice->message, "%s",
             a->message ? a->message : "");
    return 0;
}

typedef struct {
    int speaks;
    int mics;
    int messages;
    int calls;
} HookCounts;

static int hook_speak(const char *speaker, const char *text, void *ctx) {
    (void)speaker;
    (void)text;
    ((HookCounts *)ctx)->speaks++;
    return 0;
}
static int hook_mic(const char *mic, int sec, void *ctx) {
    (void)mic;
    (void)sec;
    ((HookCounts *)ctx)->mics++;
    return 0;
}
static int hook_notify(int is_call, const char *target, const char *text,
                       void *ctx) {
    (void)target;
    (void)text;
    if (is_call) ((HookCounts *)ctx)->calls++;
    else ((HookCounts *)ctx)->messages++;
    return 0;
}

int main(void) {
    char *root = test_mkdtemp("sensor_model");
    if (!root) {
        fprintf(stderr, "test_sensor_model: temp dir failed\n");
        return 1;
    }
    char sdir[1200], fdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_env_set("KEPLER_SENTINEL_MODEL", NULL);
    kl_env_set("KEPLER_DELIBERATOR_MODEL", NULL);
    kl_env_set("KEPLER_SENSOR_MODEL", NULL);
    kl_env_set("KEPLER_SENTINEL_MODEL_TIMEOUT", NULL);
    kl_env_set("KEPLER_DELIBERATOR_MODEL_TIMEOUT", NULL);
    kl_env_set("KEPLER_CHAT_BIN", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    int i_km = add_sensor(&reg, "mic", "kitchen-mic", "kitchen", err,
                          sizeof err);
    int i_kc = add_sensor(&reg, "camera", "kitchen-cam", "kitchen", err,
                          sizeof err);
    int i_kw = add_sensor(&reg, "water", "kitchen-water", "kitchen", err,
                          sizeof err);
    int i_ks = add_sensor(&reg, "speaker", "kitchen-spk", "kitchen", err,
                          sizeof err);
    int i_hs = add_sensor(&reg, "speaker", "hall-spk", "hall", err,
                          sizeof err);
    int i_hm = add_sensor(&reg, "mic", "hall-mic", "hall", err, sizeof err);
    check(i_km >= 0 && i_kc >= 0 && i_kw >= 0 && i_ks >= 0 && i_hs >= 0 &&
              i_hm >= 0 && sensor_zone_link(&reg, "kitchen", "hall") == 0,
          "registry with kitchen/hall sensors and audio devices built");

    SentinelPolicy pol;
    sentinel_policy_default(&pol);
    DeliberatorPolicy dpol;
    deliberator_policy_default(&dpol);
    long long t0 = 1700000000000LL;
    fast_memory_clear(err, sizeof err);

    // ---- core sentinel advisor: escalate, drop, downgrade, fallback -------
    SensorEvent motion;
    make_event(&reg, i_kc, "video", "motion", 0.8f, t0,
               "movement in kitchen", &motion);
    SentinelResult res;
    SentinelEscalation esc;
    SAdv sa = { 0, 0, SENTINEL_ESCALATE, "possible intruder" };
    check(sentinel_evaluate_ex(&reg, &motion, &pol, NULL, NULL, s_advice, &sa,
                               &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE && res.recorded == 1 &&
              res.model_used == 1 && sa.calls == 1 &&
              strstr(res.reason, "possible intruder") &&
              strstr(esc.reason, "possible intruder") &&
              esc.window_count >= 1,
          "model escalates recorded motion into a frozen window");

    SensorEvent motion2;
    make_event(&reg, i_kc, "video", "motion", 0.8f, t0 + 60000,
               "pet crossing kitchen", &motion2);
    sa = (SAdv){ 0, 0, SENTINEL_DROP, "pet movement" };
    check(sentinel_evaluate_ex(&reg, &motion2, &pol, NULL, NULL, s_advice,
                               &sa, &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && res.recorded == 0 &&
              res.model_used == 1 && sa.calls == 1 &&
              strstr(res.reason, "pet movement"),
          "model drops a benign non-safety event before fast memory");
    SensorEvent got[64];
    int gn = fast_memory_read(got, 64, t0 + 120000, err, sizeof err);
    check(gn >= 1 && find_event(got, gn, motion.event_id) &&
              !find_event(got, gn, motion2.event_id),
          "dropped model event is not recorded in fast memory");

    SensorEvent sound;
    make_event(&reg, i_km, "audio", "sound_anomaly", 0.9f, t0 + 120000,
               "loud clang", &sound);
    sa = (SAdv){ 0, 0, SENTINEL_RECORD, "likely dishes" };
    check(sentinel_evaluate_ex(&reg, &sound, &pol, NULL, NULL, s_advice, &sa,
                               &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.recorded == 1 &&
              res.model_used == 1 && esc.window_count == 0 &&
              strstr(res.reason, "likely dishes"),
          "model downgrades a non-safety anomaly to record");

    SensorEvent water;
    make_event(&reg, i_kw, "contact", "water", 0.95f, t0 + 180000,
               "water on kitchen floor", &water);
    sa = (SAdv){ 0, 0, SENTINEL_DROP, "model tries to ignore leak" };
    check(sentinel_evaluate_ex(&reg, &water, &pol, NULL, NULL, s_advice, &sa,
                               &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE && res.recorded == 1 &&
              res.model_used == 0 && sa.calls == 0 &&
              !strstr(res.reason, "model tries"),
          "safety-critical water bypasses advisor and stays escalate");

    SensorEvent motion3;
    make_event(&reg, i_kc, "video", "motion", 0.8f, t0 + 240000,
               "shadow in kitchen", &motion3);
    sa = (SAdv){ 0, -1, SENTINEL_ESCALATE, "fail" };
    check(sentinel_evaluate_ex(&reg, &motion3, &pol, NULL, NULL, s_advice,
                               &sa, &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.recorded == 1 &&
              res.model_used == 0 && sa.calls == 1 &&
              strstr(res.reason, "motion"),
          "advisor failure falls back to deterministic action");

    SensorEvent motion4;
    make_event(&reg, i_kc, "video", "motion", 0.8f, t0 + 300000,
               "shadow again", &motion4);
    sa = (SAdv){ 0, 0, 99, "invalid enum" };
    check(sentinel_evaluate_ex(&reg, &motion4, &pol, NULL, NULL, s_advice,
                               &sa, &esc, &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.model_used == 0 &&
              sa.calls == 1,
          "invalid advisor action falls back to deterministic action");

    // Deterministic wrapper with no model configured is unchanged.
    SensorEvent motion_plain;
    make_event(&reg, i_kc, "video", "motion", 0.8f, t0 + 700000,
               "plain motion", &motion_plain);
    check(sentinel_evaluate(&reg, &motion_plain, &pol, NULL, NULL, &esc, &res,
                            err, sizeof err) == 0 &&
              res.model_used == 0 && res.action == SENTINEL_RECORD,
          "plain sentinel_evaluate remains deterministic");

    // ---- core deliberator advisor: suppress, refine, safety, fallback -----
    SensorEvent root_sound;
    make_event(&reg, i_km, "audio", "sound_anomaly", 0.9f, t0 + 360000,
               "loud clang in kitchen", &root_sound);
    SentinelEscalation se;
    memset(&se, 0, sizeof se);
    snprintf(se.escalation_id, sizeof se.escalation_id, "esc-model");
    snprintf(se.root_event_id, sizeof se.root_event_id, "%s",
             root_sound.event_id);
    snprintf(se.category, sizeof se.category, "sound_anomaly");
    se.severity = 1;
    snprintf(se.reason, sizeof se.reason, "unusual sound");
    se.created_ms = t0 + 360000;
    se.window[0] = root_sound;
    se.window_count = 1;
    DeliberatorDecision dec;
    DAdv da = { 0, 0, 0, "Likely a dropped pan; no action needed." };
    check(deliberator_decide_ex(&reg, &se, NULL, t0 + 360000, &dpol,
                                d_advice, &da, &dec, err, sizeof err) == 0 &&
              dec.notify == 0 && dec.model_used == 1 && da.calls == 1 &&
              !strcmp(dec.message, "Likely a dropped pan; no action needed."),
          "model suppresses non-safety notification and rewrites message");

    DeliberatorHooks hooks = { hook_speak, hook_mic, hook_notify };
    HookCounts hc = {0};
    DeliberatorReport rep;
    check(deliberator_execute_ex(&reg, &se, NULL, t0 + 360000, &dpol,
                                 d_advice, &da, &hooks, &hc, &dec, &rep, err,
                                 sizeof err) == 0 &&
              dec.notify == 0 && rep.spoken == 0 && rep.calls == 0 &&
              rep.messages == 0 && hc.speaks == 0 && hc.mics == 0 &&
              hc.calls == 0 && hc.messages == 0,
          "execute respects model notify=false and runs no hooks");

    da = (DAdv){ 0, 0, 1, "Loud bang in the kitchen." };
    hc = (HookCounts){0};
    check(deliberator_decide_ex(&reg, &se, NULL, t0 + 360000, &dpol,
                                d_advice, &da, &dec, err, sizeof err) == 0 &&
              dec.notify == 1 && dec.model_used == 1 &&
              !strcmp(dec.message, "Loud bang in the kitchen."),
          "model can keep notification and supply a clearer message");
    check(deliberator_execute_ex(&reg, &se, NULL, t0 + 360000, &dpol,
                                 d_advice, &da, &hooks, &hc, &dec, &rep, err,
                                 sizeof err) == 0 &&
              hc.speaks == 2 && hc.messages == 1 && hc.calls == 1,
          "execute delivers model-refined message to speakers and contact");

    DeliberatorDecision base_dec;
    check(deliberator_decide(&reg, &se, NULL, t0 + 360000, &dpol, &base_dec,
                             err, sizeof err) == 0 &&
              base_dec.notify == 1 && base_dec.model_used == 0,
          "plain deliberator_decide remains deterministic");

    // Safety-critical water: model cannot suppress or replace the core alert.
    SensorEvent root_water;
    make_event(&reg, i_kw, "contact", "water", 0.95f, t0 + 420000,
               "water on kitchen floor", &root_water);
    SentinelEscalation sw;
    memset(&sw, 0, sizeof sw);
    snprintf(sw.escalation_id, sizeof sw.escalation_id, "esc-water");
    snprintf(sw.root_event_id, sizeof sw.root_event_id, "%s",
             root_water.event_id);
    snprintf(sw.category, sizeof sw.category, "water");
    sw.severity = 2;
    snprintf(sw.reason, sizeof sw.reason, "water/leak requires verification");
    sw.created_ms = t0 + 420000;
    sw.window[0] = root_water;
    sw.window_count = 1;
    da = (DAdv){ 0, 0, 0, "No danger, ignore it." };
    hc = (HookCounts){0};
    check(deliberator_decide_ex(&reg, &sw, NULL, t0 + 420000, &dpol,
                                d_advice, &da, &dec, err, sizeof err) == 0 &&
              dec.notify == 1 && dec.model_used == 1 &&
              strstr(dec.message, "[critical] water") &&
              strstr(dec.message, "No danger, ignore it."),
          "safety water keeps notify=1 and deterministic critical prefix");
    check(deliberator_execute_ex(&reg, &sw, NULL, t0 + 420000, &dpol,
                                 d_advice, &da, &hooks, &hc, &dec, &rep, err,
                                 sizeof err) == 0 &&
              dec.notify == 1 && hc.speaks == 2 && hc.calls == 1 &&
              hc.messages == 1,
          "safety water still speaks and notifies despite model advice");

    da = (DAdv){ 0, -1, 0, "ignored" };
    hc = (HookCounts){0};
    check(deliberator_decide_ex(&reg, &sw, NULL, t0 + 420000, &dpol,
                                d_advice, &da, &dec, err, sizeof err) == 0 &&
              dec.notify == 1 && dec.model_used == 0 && da.calls == 1 &&
              strstr(dec.message, "[critical] water"),
          "advisor failure falls back to deterministic deliberator");

    // ---- env configuration and concrete chat CLI adapter -----------------
    SensorModel model;
    kl_env_set("KEPLER_SENSOR_MODEL", "shared-small");
    kl_env_set("KEPLER_SENTINEL_MODEL", "sentinel-small");
    kl_env_set("KEPLER_SENTINEL_MODEL_TIMEOUT", "7");
    kl_env_set("KEPLER_DELIBERATOR_MODEL_TIMEOUT", "42");
    check(sensor_model_init(&model) == 2 &&
              model.sentinel_configured &&
              !strcmp(model.sentinel_model, "sentinel-small") &&
              model.sentinel_timeout_sec == 7 &&
              model.deliberator_configured &&
              !strcmp(model.deliberator_model, "shared-small") &&
              model.deliberator_timeout_sec == 42,
          "env config: specific model overrides shared fallback and timeouts");

    kl_env_set("KEPLER_SENTINEL_MODEL", "off");
    check(sensor_model_init(&model) == 1 && !model.sentinel_configured &&
              model.deliberator_configured,
          "env config: explicit off disables only that advisor");
    kl_env_set("KEPLER_DELIBERATOR_MODEL", "none");
    check(sensor_model_init(&model) == 0 && !model.sentinel_configured &&
              !model.deliberator_configured,
          "env config: none/off values leave deterministic mode");

    char args_sentinel[1200], args_delib[1200];
    char s_ok[1200], d_ok[1200], failbin[1200], badjson[1200];
    snprintf(args_sentinel, sizeof args_sentinel, "%s/args-sentinel.txt", root);
    snprintf(args_delib, sizeof args_delib, "%s/args-delib.txt", root);
    snprintf(s_ok, sizeof s_ok, "%s/fake-sentinel.sh", root);
    snprintf(d_ok, sizeof d_ok, "%s/fake-delib.sh", root);
    snprintf(failbin, sizeof failbin, "%s/fake-fail.sh", root);
    snprintf(badjson, sizeof badjson, "%s/fake-bad.sh", root);
    check(make_script(s_ok,
        "#!/bin/sh\n"
        "printf '%s\\n' \"$@\" > \"$FAKE_ARGS_FILE\"\n"
        "printf '%s\\n' '{\"type\":\"response\",\"answer\":"
        "\"{\\\"action\\\":\\\"record\\\",\\\"reason\\\":\\\"routine motion\\\"}\","
        "\"exit_code\":0,\"error\":null}'\n") == 0 &&
          make_script(d_ok,
        "#!/bin/sh\n"
        "printf '%s\\n' \"$@\" > \"$FAKE_ARGS_FILE\"\n"
        "printf '%s\\n' '{\"type\":\"response\",\"answer\":"
        "\"{\\\"notify\\\":false,\\\"message\\\":"
        "\\\"Probably a dropped pan, no action needed.\\\"}\","
        "\"exit_code\":0,\"error\":null}'\n") == 0 &&
          make_script(failbin, "#!/bin/sh\nexit 7\n") == 0 &&
          make_script(badjson, "#!/bin/sh\nprintf 'not json\\n'\n") == 0,
          "create fake chat scripts for adapter tests");

    kl_env_set("KEPLER_SENSOR_MODEL", "ignored-shared");
    kl_env_set("KEPLER_SENTINEL_MODEL", "sentinel-small");
    kl_env_set("KEPLER_DELIBERATOR_MODEL", "large-deliberator");
    kl_env_set("KEPLER_CHAT_BIN", s_ok);
    kl_env_set("FAKE_ARGS_FILE", args_sentinel);
    check(sensor_model_init(&model) == 2, "init adapter with fake chat");
    SensorEvent motion5;
    make_event(&reg, i_kc, "video", "motion", 0.85f, t0 + 480000,
               "movement near door", &motion5);
    check(sentinel_evaluate_with_model(&reg, &motion5, &pol, NULL, NULL,
                                       &model, &esc, &res, err,
                                       sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.model_used == 1 &&
              strstr(res.reason, "routine motion"),
          "adapter calls chat CLI and applies sentinel advice");
    char *args = read_text(args_sentinel);
    check(args && strstr(args, "--model\nsentinel-small\n") &&
              strstr(args, "--format\njson\n") &&
              strstr(args, "--mode\nchat\n") &&
              strstr(args, "--sys\n") &&
              strstr(args, "movement near door"),
          "adapter passes model, JSON format and event source to chat");
    free(args);

    kl_env_set("KEPLER_CHAT_BIN", d_ok);
    kl_env_set("FAKE_ARGS_FILE", args_delib);
    check(sensor_model_init(&model) == 2, "re-init adapter for deliberator");
    check(deliberator_decide_with_model(&reg, &se, NULL, t0 + 360000, &dpol,
                                        &model, &dec, err, sizeof err) == 0 &&
              dec.notify == 0 && dec.model_used == 1 &&
              !strcmp(dec.message,
                      "Probably a dropped pan, no action needed."),
          "adapter calls chat CLI and applies deliberator advice");
    args = read_text(args_delib);
    check(args && strstr(args, "--model\nlarge-deliberator\n") &&
              strstr(args, "sound_anomaly") && strstr(args, "ESCALATION"),
          "adapter sends deliberator model and escalation note");
    free(args);

    kl_env_set("KEPLER_CHAT_BIN", failbin);
    check(sensor_model_init(&model) == 2, "re-init adapter with failing chat");
    SensorEvent motion6;
    make_event(&reg, i_kc, "video", "motion", 0.85f, t0 + 540000,
               "motion for fallback", &motion6);
    check(sentinel_evaluate_with_model(&reg, &motion6, &pol, NULL, NULL,
                                       &model, &esc, &res, err,
                                       sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.model_used == 0 &&
              strstr(res.reason, "motion"),
          "adapter sentinel failure falls back deterministically");
    check(deliberator_decide_with_model(&reg, &sw, NULL, t0 + 420000, &dpol,
                                        &model, &dec, err, sizeof err) == 0 &&
              dec.notify == 1 && dec.model_used == 0 &&
              strstr(dec.message, "[critical] water"),
          "adapter deliberator failure falls back deterministically");

    kl_env_set("KEPLER_CHAT_BIN", badjson);
    check(sensor_model_init(&model) == 2, "re-init adapter with bad JSON chat");
    SensorEvent motion7;
    make_event(&reg, i_kc, "video", "motion", 0.85f, t0 + 600000,
               "motion for bad json", &motion7);
    check(sentinel_evaluate_with_model(&reg, &motion7, &pol, NULL, NULL,
                                       &model, &esc, &res, err,
                                       sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.model_used == 0 &&
              strstr(res.reason, "motion"),
          "malformed model answer falls back deterministically");

    kl_env_set("KEPLER_CHAT_BIN", NULL);
    kl_env_set("KEPLER_SENTINEL_MODEL", NULL);
    kl_env_set("KEPLER_DELIBERATOR_MODEL", NULL);
    kl_env_set("KEPLER_SENSOR_MODEL", NULL);
    kl_env_set("KEPLER_SENTINEL_MODEL_TIMEOUT", NULL);
    kl_env_set("KEPLER_DELIBERATOR_MODEL_TIMEOUT", NULL);
    kl_env_set("FAKE_ARGS_FILE", NULL);
    kl_env_set("KEPLER_SENSORS_DIR", NULL);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", NULL);
    test_rmtree(root);
    printf("test_sensor_model: %s\n", fails ? "FAILED" : "ALL OK");
    return fails ? 1 : 0;
}
