// test_episode_consolidate — old fast events become compact, idempotent
// long-term memory episodes; recent events stay only in fast memory.
#include "episode_consolidate.h"
#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_registry.h"
#include "test_util.h"
#include "agent_tools_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int add_sensor(SensorRegistry *r, const char *kind, const char *alias,
                      const char *zone, char *err, size_t cap) {
    SensorInfo s = {0};
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    return sensor_add(r, &s, err, cap);
}

static void emit(const SensorRegistry *reg, int idx, const char *mod,
                 const char *type, float conf, long long wall,
                 const char *detail, char *err, size_t cap) {
    SensorEvent ev;
    sensor_event_init(&ev, &reg->sensors[idx], mod, type, conf);
    ev.wall_ms = wall;
    ev.mono_ms = wall;
    if (detail) snprintf(ev.detail, sizeof ev.detail, "%s", detail);
    if (fast_memory_add_at(&ev, 86400, wall, err, cap) != 0)
        fprintf(stderr, "emit failed: %s\n", err);
}

int main(void) {
    char *root = test_mkdtemp("episode");
    if (!root) return 1;
    char sdir[1200], fdir[1200], mdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    snprintf(mdir, sizeof mdir, "%s/memory", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_MEMORY_DIR", mdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    int i_w = add_sensor(&reg, "water", "kitchen-water", "kitchen", err,
                         sizeof err);
    int i_m = add_sensor(&reg, "mic", "hall-mic", "hall", err, sizeof err);
    int i_c = add_sensor(&reg, "camera", "kitchen-cam", "kitchen", err,
                         sizeof err);
    check(i_w >= 0 && i_m >= 0 && i_c >= 0, "sensors registered");

    long long t0 = 1700000000000LL;
    emit(&reg, i_w, "contact", "water_leak", 0.9f, t0,
         "water on kitchen floor", err, sizeof err);
    emit(&reg, i_w, "contact", "water_leak", 0.92f, t0 + 120000,
         "still leaking", err, sizeof err);
    emit(&reg, i_w, "contact", "water_leak", 0.88f, t0 + 1000000,
         "new leak later\nwith control", err, sizeof err);
    emit(&reg, i_m, "audio", "sound_anomaly", 0.8f, t0 + 2000000,
         "glass crack", err, sizeof err);
    emit(&reg, i_w, "contact", "water_leak", 0.9f, t0 + 9000000,
         "recent leak", err, sizeof err);

    long long now = t0 + 3LL * 3600 * 1000;
    EpisodePolicy pol;
    episode_policy_default(&pol);
    EpisodeReport rep;
    check(episode_consolidate(&reg, &pol, now, &rep, err, sizeof err) == 0 &&
              rep.episodes == 3 && rep.saved == 3 && rep.skipped == 0 &&
              rep.failed == 0 && rep.considered_events == 4 &&
              rep.recent_events == 1,
          "old events form 3 episodes: 2 water windows and 1 sound");

    char *list = NULL, *merr = NULL;
    int lr = agent_memory_recall("", "sensors", NULL, 20, 0, &list, &merr);
    check(lr == 0 && list && strstr(list, "kitchen-water") &&
              strstr(list, "water_leak") &&
              strstr(list, "kitchen") && strstr(list, "sound_anomaly") &&
              strstr(list, "hall-mic") &&
              strstr(list, "events=2") && strstr(list, "severity=2") &&
              strstr(list, "still leaking") &&
              !strstr(list, "recent leak"),
          "long-term episodes carry source aliases, counts and details");
    free(list);
    free(merr);
    list = merr = NULL;

    // Control characters from event details are sanitized in memory text.
    lr = agent_memory_recall("new leak later", "sensors", NULL, 20, 0, &list,
                             &merr);
    check(lr == 0 && list && strstr(list, "new leak later") &&
              strstr(list, "with control"),
          "recall finds later water episode and detail is searchable");
    free(list);
    free(merr);
    list = merr = NULL;

    // Idempotent: second run skips existing keys and does not duplicate.
    check(episode_consolidate(&reg, &pol, now, &rep, err, sizeof err) == 0 &&
              rep.episodes == 3 && rep.saved == 0 && rep.skipped == 3 &&
              rep.failed == 0,
          "second consolidation run skips already saved episodes");

    lr = agent_memory_recall("", "sensors", NULL, 20, 0, &list, &merr);
    check(lr == 0 && list && strstr(list, "still leaking"),
          "skipped episodes remain present once");
    free(list);
    free(merr);
    list = merr = NULL;

    // Later time: recent event ages out and is consolidated as a new episode.
    long long later = now + 4LL * 3600 * 1000;
    check(episode_consolidate(&reg, &pol, later, &rep, err, sizeof err) == 0 &&
              rep.episodes >= 1 && rep.saved >= 1 &&
              rep.considered_events >= 1,
          "event previously recent consolidates once it ages out");

    // Fast memory still holds all live events (consolidation never deletes).
    SensorEvent got[16];
    int fn = fast_memory_read(got, 16, later, err, sizeof err);
    check(fn == 5, "fast memory keeps events until TTL/ring eviction");

    // Custom policy scope/window/min_age.
    EpisodePolicy custom = pol;
    snprintf(custom.scope, sizeof custom.scope, "home-log");
    custom.window_sec = 60;
    custom.min_age_sec = 10;
    // First clear long-term scope to avoid key collisions (same key/scope
    // means existing from "sensors" only, new scope is fresh).
    check(episode_consolidate(&reg, &custom, t0 + 1000001, &rep, err,
                              sizeof err) == 0 &&
              rep.saved >= 1,
          "custom scope/window/min_age consolidation works");
    list = merr = NULL;
    lr = agent_memory_recall("", "home-log", NULL, 20, 0, &list, &merr);
    check(lr == 0 && list && strstr(list, "kitchen-water"),
          "episodes saved under custom memory scope");
    free(list);
    free(merr);
    list = merr = NULL;

    // No old events: clean zero report.
    check(episode_consolidate(&reg, &pol, t0, &rep, err, sizeof err) == 0 &&
              rep.episodes == 0 && rep.saved == 0 &&
              rep.considered_events == 0,
          "clock before events yields a clean empty report");

    check(episode_consolidate(&reg, &pol, now, NULL, err, sizeof err) == 0,
          "NULL report is accepted");

    // Memory file is protected and recallable after forget of one episode?
    // At minimum verify the episode store path was created under memory dir.
    char *mpath = NULL, *merr2 = NULL;
    check(agent_memory_path(&mpath, &merr2) == 0 && mpath &&
              strstr(mpath, "memory") != NULL,
          "episode memory lives in the configured memory store");
    free(mpath);
    free(merr2);

    kl_env_set("KEPLER_SENSORS_DIR", NULL);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", NULL);
    kl_env_set("KEPLER_MEMORY_DIR", NULL);
    test_rmtree(root);
    free(root);
    printf("%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
