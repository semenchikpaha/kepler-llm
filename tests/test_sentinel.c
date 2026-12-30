// test_sentinel — deterministic sensor simulators, sentinel filtering,
// deduplication, neighbor probing and escalation windows.
#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_registry.h"
#include "sensor_sim.h"
#include "sentinel.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

typedef struct {
    SensorSim *sim;
    const SensorRegistry *reg;
    int calls;
    int camera_calls;
    int seen;
} ProbeCtx;

static int probe_neighbors(const SensorInfo *sensor, const SensorRegistry *reg,
                           SensorEvent *out, int max, long long now,
                           void *ctx) {
    ProbeCtx *pc = (ProbeCtx *)ctx;
    pc->calls++;
    if (pc->seen < 16) pc->seen++;
    pc->sim->now_ms = now;
    if (!strcmp(sensor->kind, "camera") && max >= 1) {
        pc->camera_calls++;
        if (sensor_sim_emit(pc->sim, reg, sensor->sensor_id, "video",
                            "person", 0.86f,
                            "person visible in simulated camera", &out[0],
                            NULL, 0) == 0)
            return 1;
    }
    return 0;
}

static int add_sensor(SensorRegistry *r, const char *kind, const char *alias,
                      const char *zone, const char *private_zones,
                      int raw_ttl, char *err, size_t cap) {
    SensorInfo s = {0};
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    if (private_zones)
        snprintf(s.private_zones, sizeof s.private_zones, "%s",
                 private_zones);
    s.raw_ttl_sec = raw_ttl;
    return sensor_add(r, &s, err, cap);
}

static int find_ev(const SensorEvent *evs, int n, const char *event_id) {
    for (int i = 0; i < n; i++)
        if (!strcmp(evs[i].event_id, event_id)) return 1;
    return 0;
}

static int count_sensor(const SensorEvent *evs, int n, const char *sensor_id) {
    int c = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(evs[i].sensor_id, sensor_id)) c++;
    return c;
}

int main(void) {
    char *root = test_mkdtemp("sentinel");
    if (!root) {
        fprintf(stderr, "test_sentinel: temp dir failed\n");
        return 1;
    }
    char sdir[1200], fdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    int i_km = add_sensor(&reg, "mic", "kitchen-mic", "kitchen", NULL, 0,
                          err, sizeof err);
    int i_kc = add_sensor(&reg, "camera", "kitchen-cam", "kitchen", NULL, 300,
                          err, sizeof err);
    int i_kw = add_sensor(&reg, "water", "kitchen-water", "kitchen", NULL, 0,
                          err, sizeof err);
    int i_kd = add_sensor(&reg, "door", "kitchen-door", "kitchen", NULL, 0,
                          err, sizeof err);
    int i_hc = add_sensor(&reg, "camera", "hall-cam", "hall", NULL, 300,
                          err, sizeof err);
    int i_hm = add_sensor(&reg, "mic", "hall-mic", "hall", NULL, 0,
                          err, sizeof err);
    int i_bc = add_sensor(&reg, "camera", "bed-cam", "bedroom", "bedroom", 60,
                          err, sizeof err);
    check(i_km >= 0 && i_kc >= 0 && i_kw >= 0 && i_kd >= 0 && i_hc >= 0 &&
              i_hm >= 0 && i_bc >= 0 && sensor_zone_link(&reg, "kitchen",
                                                         "hall") == 0,
          "simulated sensor registry with kitchen/hall zones built");
    check(sensors_save(&reg, err, sizeof err) == 0,
          "registry saved for scenario");

    SensorSim sim;
    sensor_sim_init(&sim, 1700000000000LL);
    fast_memory_clear(err, sizeof err);
    SentinelPolicy policy;
    sentinel_policy_default(&policy);

    // ---- recorder path + dedup + noise/confidence filtering ----------------
    SensorEvent motion;
    check(sensor_sim_emit(&sim, &reg, "kitchen-cam", "video", "motion", 0.8f,
                          "movement in kitchen", &motion, err, sizeof err) == 0,
          "simulated camera emits deterministic motion observation");
    SentinelResult res;
    SentinelEscalation esc;
    check(sentinel_evaluate(&reg, &motion, &policy, NULL, NULL, &esc, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_RECORD &&
              !strcmp(res.category, "motion") && res.severity == 0 &&
              res.recorded == 1 && esc.window_count == 0,
          "motion is recorded in fast memory without neighbor escalation");

    SensorEvent got[32];
    int n = fast_memory_read(got, 32, sim.now_ms, err, sizeof err);
    check(n == 1 && find_ev(got, n, motion.event_id),
          "recorded event lands in fast memory with its event_id");

    sensor_sim_advance(&sim, 1000);
    SensorEvent dup_motion;
    sensor_sim_emit(&sim, &reg, "kitchen-cam", "video", "motion", 0.82f,
                    "second motion" , &dup_motion, NULL, 0);
    check(sentinel_evaluate(&reg, &dup_motion, &policy, NULL, NULL, NULL,
                            &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && res.duplicate == 1 &&
              !res.recorded,
          "duplicate same-zone candidate is dropped before recording");

    sensor_sim_advance(&sim, 10000);
    SensorEvent weak;
    sensor_sim_emit(&sim, &reg, "kitchen-cam", "video", "motion", 0.10f,
                    "weak motion", &weak, NULL, 0);
    check(sentinel_evaluate(&reg, &weak, &policy, NULL, NULL, NULL, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && !res.recorded &&
              strstr(res.reason, "confidence"),
          "low-confidence candidate is dropped");

    SensorEvent noise;
    sensor_sim_emit(&sim, &reg, "kitchen-mic", "audio", "noise", 0.9f,
                    "background hum", &noise, NULL, 0);
    check(sentinel_evaluate(&reg, &noise, &policy, NULL, NULL, NULL, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && !strcmp(res.category, "noise") &&
              !res.recorded,
          "ordinary noise is filtered as noise");

    SensorEvent bed;
    check(sensor_sim_emit(&sim, &reg, "bed-cam", "video", "motion", 0.9f,
                          "should not capture", &bed, err, sizeof err) < 0,
          "simulator refuses private-zone sensor");
    sensor_event_init(&bed, &reg.sensors[i_bc], "video", "motion", 0.9f);
    bed.wall_ms = sim.now_ms;
    check(sentinel_evaluate(&reg, &bed, &policy, NULL, NULL, NULL, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && !res.recorded &&
              strstr(res.reason, "private"),
          "sentinel refuses private-zone event even if injected directly");

    // ---- strange sound -> neighbor cameras -> frozen escalation window ----
    sensor_sim_advance(&sim, 10000); // 21s after the recorded motion
    SensorEvent sound;
    sensor_sim_emit(&sim, &reg, "kitchen-mic", "audio", "sound_anomaly", 0.92f,
                    "glass-like crack", &sound, NULL, 0);
    ProbeCtx pc = { &sim, &reg, 0, 0, 0 };
    check(sentinel_evaluate(&reg, &sound, &policy, probe_neighbors, &pc, &esc,
                            &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE &&
              !strcmp(res.category, "sound_anomaly") && res.severity == 1 &&
              res.recorded == 1 && res.neighbor_sensors == 5 &&
              res.neighbor_events == 2 && pc.calls == 5 && pc.camera_calls == 2,
          "strange sound probes neighbor sensors and collects camera events");
    check(!strncmp(esc.escalation_id, "esc-", 4) &&
              !strcmp(esc.root_event_id, sound.event_id) &&
              esc.neighbor_sensors_checked == 5 &&
              esc.neighbor_observations == 2 &&
              esc.window_count == 4,
          "escalation freezes root, recent context and neighbor observations");
    int has_root = 0, has_motion_ctx = 0, has_hall = 0, has_kitchen = 0;
    for (int i = 0; i < esc.window_count; i++) {
        if (!strcmp(esc.window[i].event_id, sound.event_id)) has_root = 1;
        if (!strcmp(esc.window[i].event_id, motion.event_id))
            has_motion_ctx = 1;
        if (!strcmp(esc.window[i].sensor_id,
                    reg.sensors[i_hc].sensor_id))
            has_hall++;
        if (!strcmp(esc.window[i].sensor_id,
                    reg.sensors[i_kc].sensor_id))
            has_kitchen++;
    }
    check(has_root && has_motion_ctx && has_hall == 1 && has_kitchen == 2,
          "frozen window includes root, prior context and both neighbor cams");
    for (int i = 1; i < esc.window_count; i++)
        if (esc.window[i - 1].wall_ms > esc.window[i].wall_ms) has_root = 0;
    check(has_root == 1, "frozen window is ordered chronologically");

    n = fast_memory_read(got, 32, sim.now_ms, err, sizeof err);
    check(n == 4 && find_ev(got, n, sound.event_id) &&
              count_sensor(got, n, reg.sensors[i_kc].sensor_id) == 2 &&
              count_sensor(got, n, reg.sensors[i_hc].sensor_id) == 1,
          "root and neighbor observations are persisted in fast memory");

    sensor_sim_advance(&sim, 1000);
    SensorEvent sound2;
    sensor_sim_emit(&sim, &reg, "kitchen-mic", "audio", "sound_anomaly", 0.95f,
                    "same crack again", &sound2, NULL, 0);
    ProbeCtx pc2 = { &sim, &reg, 0, 0, 0 };
    check(sentinel_evaluate(&reg, &sound2, &policy, probe_neighbors, &pc2, NULL,
                            &res, err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && res.duplicate == 1 &&
              pc2.calls == 0,
          "duplicate anomaly is dropped before waking neighbor probes");

    // ---- water escalation uses context from fast memory -------------------
    sensor_sim_advance(&sim, 10000);
    SensorEvent water;
    sensor_sim_emit(&sim, &reg, "kitchen-water", "contact", "water_leak", 0.9f,
                    "water on kitchen floor", &water, NULL, 0);
    check(sentinel_evaluate(&reg, &water, &policy, NULL, NULL, &esc, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE &&
              !strcmp(res.category, "water") && res.severity == 2 &&
              esc.neighbor_sensors_checked == 5 &&
              esc.window_count == 4 && esc.window_count <= SENTINEL_WINDOW_MAX,
          "water leak escalates with recent fast-memory context");

    // ---- fall from two cameras: first escalates, second is deduplicated ---
    sensor_sim_advance(&sim, 10000);
    SensorEvent fall;
    sensor_sim_emit(&sim, &reg, "kitchen-cam", "video", "fall", 0.88f,
                    "person down", &fall, NULL, 0);
    check(sentinel_evaluate(&reg, &fall, &policy, NULL, NULL, &esc, &res, err,
                            sizeof err) == 0 &&
              res.action == SENTINEL_ESCALATE &&
              !strcmp(res.category, "fall") && res.severity == 2 &&
              res.recorded == 1,
          "fall escalates as a critical safety category");
    sensor_sim_advance(&sim, 1000);
    SensorEvent fall2;
    sensor_sim_emit(&sim, &reg, "hall-cam", "video", "fall", 0.9f,
                    "same fall from hall", &fall2, NULL, 0);
    check(sentinel_evaluate(&reg, &fall2, &policy, NULL, NULL, NULL, &res, err,
                            sizeof err) == 0 &&
              res.action == SENTINEL_DROP && res.duplicate == 1,
          "same fall from a camera in the adjacent zone is deduplicated");

    // ---- custom policy TTL and unknown sensor ------------------------------
    fast_memory_clear(err, sizeof err);
    SentinelPolicy shortp = policy;
    shortp.fast_ttl_sec = 120;
    sensor_sim_advance(&sim, 10000);
    SensorEvent door;
    sensor_sim_emit(&sim, &reg, "kitchen-door", "contact", "door_open", 0.7f,
                    "door ajar", &door, NULL, 0);
    check(sentinel_evaluate(&reg, &door, &shortp, NULL, NULL, NULL, &res, err,
                            sizeof err) == 0 &&
              res.action == SENTINEL_RECORD &&
              fast_memory_read(got, 8, sim.now_ms, err, sizeof err) == 1 &&
              got[0].ttl_sec == 120,
          "sentinel records with the policy fast TTL");

    SensorEvent orphan;
    sensor_event_init(&orphan, &reg.sensors[i_kc], "video", "motion", 0.9f);
    snprintf(orphan.sensor_id, sizeof orphan.sensor_id, "s-ghost");
    orphan.wall_ms = sim.now_ms;
    check(sentinel_evaluate(&reg, &orphan, &policy, NULL, NULL, NULL, &res,
                            err, sizeof err) == 0 &&
              res.action == SENTINEL_DROP && !strcmp(res.reason,
                                                     "unknown sensor"),
          "event from an unknown sensor is refused");

    kl_env_set("KEPLER_SENSORS_DIR", NULL);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", NULL);
    test_rmtree(root);
    free(root);
    printf("%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
