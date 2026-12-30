// test_sensor_policy — validated sensor policy store, safety invariants,
// sentinel action overrides, at-rest protection and model-facing structured
// edit tools (sensor_policy_get / sensor_policy_set).
#include "agent_tools.h"
#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_policy.h"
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

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static char *read_raw(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = 0;
    fclose(f);
    if (len) *len = got;
    return buf;
}

static int has(const char *s, const char *sub) {
    return s && strstr(s, sub) != NULL;
}

int main(void) {
    char *root = test_mkdtemp("sensorpolicy");
    if (!root) return 1;
    char sdir[1200], fdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorPolicyConfig def, cfg, loaded;
    sensor_policy_default(&def);
    check(def.schema == SENSOR_POLICY_SCHEMA &&
              def.sentinel.min_confidence > 0.34f &&
              def.sentinel.min_confidence < 0.36f &&
              def.sentinel.dedup_window_sec == 5 &&
              def.sentinel.neighbor_window_sec == 30 &&
              def.sentinel.fast_ttl_sec == SENSOR_EVENT_DEFAULT_TTL_SEC &&
              def.sentinel.override_mask == 0 &&
              !strcmp(def.deliberator.contact_target, "owner") &&
              def.deliberator.mic_capture_sec == 8 &&
              def.episodes.window_sec == EPISODE_DEFAULT_WINDOW_SEC &&
              def.episodes.min_age_sec == EPISODE_DEFAULT_MIN_AGE_SEC &&
              !strcmp(def.episodes.scope, "sensors"),
          "defaults cover sentinel, deliberator, episodes and no overrides");
    check(sensor_policy_validate(&def, err, sizeof err) == 0,
          "default policy validates");

    check(sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.dedup_window_sec == 5 &&
              !strcmp(loaded.episodes.scope, "sensors"),
          "missing policy file loads defaults");

    // ---- save/load roundtrip with a safe category override ---------------
    cfg = def;
    cfg.sentinel.min_confidence = 0.6f;
    cfg.sentinel.dedup_window_sec = 9;
    cfg.sentinel.neighbor_window_sec = 45;
    cfg.sentinel.fast_ttl_sec = 7200;
    check(sentinel_policy_set_override(&cfg.sentinel, "sound_anomaly",
                                       SENTINEL_RECORD, err,
                                       sizeof err) == 0,
          "non-safety category action override is accepted");
    snprintf(cfg.deliberator.owner_name, sizeof cfg.deliberator.owner_name,
             "Alice");
    snprintf(cfg.deliberator.contact_target,
             sizeof cfg.deliberator.contact_target, "+7-999-000");
    cfg.deliberator.mic_capture_sec = 12;
    cfg.deliberator.user_confidence = 0.55f;
    cfg.deliberator.require_owner_match = 1;
    cfg.episodes.window_sec = 600;
    cfg.episodes.min_age_sec = 1800;
    snprintf(cfg.episodes.scope, sizeof cfg.episodes.scope, "home-sensors");
    check(sensor_policy_save(&cfg, err, sizeof err) == 0,
          "custom policy saves");
    struct stat st;
#if defined(_WIN32)
    check(stat(sensor_policy_path(), &st) == 0,
          "policy file exists (mode is platform-defined on Windows)");
#else
    check(stat(sensor_policy_path(), &st) == 0 &&
              (st.st_mode & 0777) == 0600,
          "policy file is created with mode 0600");
#endif
    check(sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence > 0.59f &&
              loaded.sentinel.dedup_window_sec == 9 &&
              loaded.sentinel.neighbor_window_sec == 45 &&
              loaded.sentinel.fast_ttl_sec == 7200 &&
              !strcmp(loaded.deliberator.owner_name, "Alice") &&
              !strcmp(loaded.deliberator.contact_target, "+7-999-000") &&
              loaded.deliberator.mic_capture_sec == 12 &&
              loaded.deliberator.user_confidence > 0.54f &&
              loaded.deliberator.require_owner_match == 1 &&
              loaded.episodes.window_sec == 600 &&
              loaded.episodes.min_age_sec == 1800 &&
              !strcmp(loaded.episodes.scope, "home-sensors") &&
              sentinel_policy_action_for(&loaded.sentinel, "sound_anomaly") ==
                  SENTINEL_RECORD,
          "saved policy roundtrips all fields and overrides");
    char *js = sensor_policy_to_json(&loaded);
    check(has(js, "\"sound_anomaly\": \"record\"") &&
              has(js, "\"scope\": \"home-sensors\"") &&
              has(js, "\"require_owner_match\": true"),
          "canonical JSON exposes the effective policy");
    free(js);

    // ---- validation ranges and architectural safety invariants -----------
    SensorPolicyConfig bad = def;
    bad.sentinel.min_confidence = 0.0f;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "min_confidence below 0.01 is rejected");
    bad = def;
    bad.sentinel.min_confidence = 1.5f;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "min_confidence above 1.0 is rejected");
    bad = def;
    bad.sentinel.dedup_window_sec = 0;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "zero dedup window is rejected");
    bad = def;
    bad.sentinel.fast_ttl_sec = 10;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "too small fast TTL is rejected");
    bad = def;
    bad.deliberator.mic_capture_sec = 61;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "too long mic capture is rejected");
    bad = def;
    bad.deliberator.contact_target[0] = 0;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "empty contact target is rejected");
    bad = def;
    bad.deliberator.owner_name[0] = '\n';
    bad.deliberator.owner_name[1] = 0;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "control characters in owner name are rejected");
    bad = def;
    bad.episodes.scope[0] = 0;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "empty episode scope is rejected");
    bad = def;
    bad.episodes.window_sec = 0;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0,
          "zero episode window is rejected");

    static const char *const safety[] = {
        "smoke", "fire", "water", "fall", "intrusion"
    };
    int safety_ok = 1;
    for (size_t i = 0; i < sizeof safety / sizeof safety[0]; i++) {
        SentinelAction a = SENTINEL_RECORD;
        if (sentinel_policy_set_override(&def.sentinel, safety[i], a, err,
                                         sizeof err) == 0 ||
            !has(err, "safety-critical"))
            safety_ok = 0;
        a = SENTINEL_DROP;
        if (sentinel_policy_set_override(&def.sentinel, safety[i], a, err,
                                         sizeof err) == 0 ||
            !has(err, "safety-critical"))
            safety_ok = 0;
        if (sentinel_policy_set_override(&def.sentinel, safety[i],
                                         SENTINEL_ESCALATE, err,
                                         sizeof err) != 0)
            safety_ok = 0;
    }
    check(safety_ok, "safety-critical categories cannot be downgraded");
    SentinelAction tmpa;
    check(sentinel_policy_set_override(&def.sentinel, "bogus", SENTINEL_RECORD,
                                       err, sizeof err) != 0 &&
              sentinel_action_from_name("escalate", &tmpa) == 0 &&
              tmpa == SENTINEL_ESCALATE &&
              sentinel_action_from_name("nonsense", &tmpa) != 0,
          "unknown categories/actions are rejected");
    bad = def;
    bad.sentinel.override_mask = 1u << sentinel_category_index("water");
    bad.sentinel.override_action[sentinel_category_index("water")] =
        SENTINEL_RECORD;
    check(sensor_policy_validate(&bad, err, sizeof err) != 0 &&
              has(err, "safety-critical"),
          "tampered safety override fails validation");

    // ---- malformed / partial / forward-compatible files -------------------
    write_text(sensor_policy_path(), "{bad");
    check(sensor_policy_load(&loaded, err, sizeof err) != 0 &&
              has(err, "invalid sensor policy"),
          "malformed policy JSON fails loudly");
    write_text(sensor_policy_path(),
               "{\"schema\":2,\"sentinel\":{}}");
    check(sensor_policy_load(&loaded, err, sizeof err) != 0,
          "unsupported schema version is rejected");
    write_text(sensor_policy_path(),
               "{\"sentinel\":{\"min_confidence\":0.5}}");
    check(sensor_policy_load(&loaded, err, sizeof err) != 0,
          "missing schema is rejected");
    write_text(sensor_policy_path(),
               "{\"schema\":1,\"sentinel\":{\"min_confidence\":0.7},"
               "\"future\":{\"x\":1}}");
    check(sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence > 0.69f &&
              loaded.sentinel.dedup_window_sec == 5 &&
              !strcmp(loaded.episodes.scope, "sensors"),
          "partial policy merges defaults and ignores future keys");
    remove(sensor_policy_path());

    // ---- sentinel honors an action override -------------------------------
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    SensorInfo si = {0};
    snprintf(si.kind, sizeof si.kind, "mic");
    snprintf(si.alias, sizeof si.alias, "kitchen-mic");
    snprintf(si.zone, sizeof si.zone, "kitchen");
    int idx = sensor_add(&reg, &si, err, sizeof err);
    long long t0 = 1700000000000LL;
    SensorEvent ev;
    memset(&ev, 0, sizeof ev);
    sensor_event_init(&ev, &reg.sensors[idx], "audio", "sound_anomaly", 0.9f);
    ev.wall_ms = t0;
    ev.mono_ms = t0;
    ev.seq = 1;
    SentinelPolicy sp;
    sentinel_policy_default(&sp);
    fast_memory_clear(err, sizeof err);
    SentinelResult res;
    check(idx >= 0 &&
              sentinel_evaluate(&reg, &ev, &sp, NULL, NULL, NULL, &res, err,
                                sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE,
          "default sound_anomaly escalates");
    fast_memory_clear(err, sizeof err);
    check(sentinel_policy_set_override(&sp, "sound_anomaly", SENTINEL_RECORD,
                                       err, sizeof err) == 0,
          "test override installed in sentinel policy");
    ev.wall_ms = t0 + 100000;
    ev.mono_ms = ev.wall_ms;
    ev.seq = 2;
    check(sentinel_evaluate(&reg, &ev, &sp, NULL, NULL, NULL, &res, err,
                            sizeof err) == 0 &&
              res.action == SENTINEL_RECORD && res.recorded == 1,
          "sentinel follows the configured category action");

    // ---- structured model tools -------------------------------------------
    remove(sensor_policy_path());
    AgentToolSet all = agent_tools(0), plan = agent_tools(1);
    int has_get = 0, has_set = 0, has_get_plan = 0, has_set_plan = 0;
    for (int i = 0; i < all.n; i++) {
        if (!strcmp(all.v[i].name, "sensor_policy_get")) has_get = 1;
        if (!strcmp(all.v[i].name, "sensor_policy_set")) has_set = 1;
    }
    for (int i = 0; i < plan.n; i++) {
        if (!strcmp(plan.v[i].name, "sensor_policy_get")) has_get_plan = 1;
        if (!strcmp(plan.v[i].name, "sensor_policy_set")) has_set_plan = 1;
    }
    check(has_get && has_set && has_get_plan && !has_set_plan &&
              !agent_tool_needs_approval("sensor_policy_get") &&
              agent_tool_needs_approval("sensor_policy_set"),
          "policy tools: get is read-only, set needs approval");

    char *out = NULL;
    int rc = agent_tool_run("sensor_policy_get", "{}", &out);
    check(rc == 0 && has(out, "\"min_confidence\": 0.35") &&
              has(out, "\"category_actions\": {}"),
          "sensor_policy_get returns effective defaults");
    free(out);
    out = NULL;

    rc = agent_tool_run("sensor_policy_set",
                        "{\"min_confidence\":0.6,\"dedup_window_sec\":9,"
                        "\"category_actions\":\"sound_anomaly=record,"
                        "noise=drop\",\"owner_name\":\"Alice\","
                        "\"episode_scope\":\"home\"}",
                        &out);
    check(rc == 0 && has(out, "\"min_confidence\": 0.6") &&
              sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence > 0.59f &&
              loaded.sentinel.dedup_window_sec == 9 &&
              loaded.sentinel.override_mask != 0 &&
              sentinel_policy_action_for(&loaded.sentinel, "sound_anomaly") ==
                  SENTINEL_RECORD &&
              !strcmp(loaded.deliberator.owner_name, "Alice") &&
              !strcmp(loaded.episodes.scope, "home"),
          "sensor_policy_set applies validated structured fields");
    free(out);
    out = NULL;

    rc = agent_tool_run("sensor_policy_set",
                        "{\"category_actions\":\"water=record\"}", &out);
    check(rc == -1 && has(out, "safety-critical"),
          "tool rejects downgrading a safety-critical category");
    free(out);
    out = NULL;
    check(sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence > 0.59f &&
              sentinel_policy_action_for(&loaded.sentinel, "water") ==
                  SENTINEL_ESCALATE,
          "rejected edit leaves the stored policy unchanged");

    rc = agent_tool_run("sensor_policy_set", "{\"bogus\":1}", &out);
    check(rc == -1 && has(out, "unknown policy field"),
          "tool rejects unknown policy fields");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set", "{\"min_confidence\":0}", &out);
    check(rc == -1 && has(out, "min_confidence"), "tool rejects bad ranges");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set", "{\"category_actions\":\"nope=drop\"}",
                        &out);
    check(rc == -1, "tool rejects unknown categories");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set", "{bad", &out);
    check(rc == -1 && has(out, "malformed"), "tool rejects malformed JSON");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set", "{}", &out);
    check(rc == -1 && has(out, "no policy fields"),
          "tool rejects an empty edit");
    free(out);
    out = NULL;

    rc = agent_tool_run("sensor_policy_set", "{\"reset\":\"sentinel\"}", &out);
    check(rc == 0 && sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence < 0.36f &&
              loaded.sentinel.dedup_window_sec == 5 &&
              loaded.sentinel.override_mask == 0 &&
              !strcmp(loaded.deliberator.owner_name, "Alice") &&
              !strcmp(loaded.episodes.scope, "home"),
          "reset sentinel keeps other policy sections");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set", "{\"reset\":\"all\"}", &out);
    check(rc == 0 && sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.dedup_window_sec == 5 &&
              !loaded.deliberator.owner_name[0] &&
              !strcmp(loaded.episodes.scope, "sensors"),
          "reset all restores defaults");
    free(out);
    out = NULL;

    rc = agent_tool_run("sensor_policy_set",
                        "{\"category_actions\":\"door=drop\"}", &out);
    check(rc == 0, "tool sets a safe override");
    free(out);
    out = NULL;
    rc = agent_tool_run("sensor_policy_set",
                        "{\"clear_category_actions\":\"door\"}", &out);
    check(rc == 0 && sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              sentinel_policy_action_for(&loaded.sentinel, "door") ==
                  SENTINEL_RECORD,
          "clear_category_actions restores the default action");
    free(out);
    out = NULL;

    // ---- at-rest protection -------------------------------------------------
    const char *pass = "sensor policy passphrase";
    kl_env_set("KEPLER_ATREST_PASSPHRASE", pass);
    kl_atrest_clear_session();
    check(sensor_policy_tool_set("{\"min_confidence\":0.42}", &out) == 0,
          "policy edit works with at-rest passphrase");
    free(out);
    out = NULL;
    size_t rawlen = 0;
    char *raw = read_raw(sensor_policy_path(), &rawlen);
    check(kl_atrest_file_is_encrypted(sensor_policy_path()) == 1 && raw &&
              has(raw, "KEPLER-ATREST-V1") &&
              !has(raw, "min_confidence"),
          "active passphrase encrypts policy.json");
    free(raw);
    check(sensor_policy_load(&loaded, err, sizeof err) == 0 &&
              loaded.sentinel.min_confidence > 0.41f,
          "correct passphrase decrypts policy.json");
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong passphrase");
    kl_atrest_clear_session();
    check(sensor_policy_load(&loaded, err, sizeof err) != 0 &&
              sensor_policy_tool_get(&out) == -1 &&
              has(out, "ERROR:"),
          "wrong passphrase refuses the policy store and get tool");
    free(out);
    out = NULL;
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_atrest_clear_session();
    kl_env_set("KEPLER_SENSORS_DIR", NULL);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", NULL);
    test_rmtree(root);
    free(root);
    printf("%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
