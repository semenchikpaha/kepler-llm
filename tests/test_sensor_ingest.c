// test_sensor_ingest — live detector ingress: sentinel -> deliberator
// pipeline, model-free deterministic routing, inbox submit/drain and daemon
// sensor tick integration with injectable hooks.
#include "deliberator.h"
#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "schedule_cli.h"
#include "sensor_event.h"
#include "sensor_ingest.h"
#include "sensor_model.h"
#include "sensor_policy.h"
#include "sensor_registry.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int add_sensor(SensorRegistry *r, const char *kind, const char *alias,
                      const char *zone, char *err, size_t cap) {
    SensorInfo s;
    memset(&s, 0, sizeof s);
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    return sensor_add(r, &s, err, cap) >= 0 ? 0 : -1;
}

typedef struct {
    int speaks;
    int mics;
    int messages;
    int calls;
    char last_speaker[64];
    char last_mic[64];
    char last_text[256];
} HookLog;

static int h_speak(const char *speaker, const char *text, void *ctx) {
    HookLog *h = (HookLog *)ctx;
    h->speaks++;
    snprintf(h->last_speaker, sizeof h->last_speaker, "%s", speaker);
    snprintf(h->last_text, sizeof h->last_text, "%s", text);
    return 0;
}

static int h_mic(const char *mic, int seconds, void *ctx) {
    (void)seconds;
    HookLog *h = (HookLog *)ctx;
    h->mics++;
    snprintf(h->last_mic, sizeof h->last_mic, "%s", mic);
    return 0;
}

static int h_notify(int is_call, const char *target, const char *text,
                    void *ctx) {
    (void)target;
    HookLog *h = (HookLog *)ctx;
    (void)text;
    if (is_call) h->calls++;
    else h->messages++;
    return 0;
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static size_t inbox_count(void) {
    KlDirList list;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) != 0)
        return 0;
    size_t n = list.count;
    kl_dir_list_free(&list);
    return n;
}

static int fast_has_type(const SensorEvent *evs, int n, const char *type) {
    for (int i = 0; i < n; i++)
        if (!strcmp(evs[i].type, type)) return 1;
    return 0;
}

typedef struct {
    int calls;
    SensorIngestOutcome last;
} SinkLog;

static void test_sink(const SensorIngestOutcome *out, void *ctx) {
    SinkLog *s = (SinkLog *)ctx;
    s->calls++;
    s->last = *out;
}

int main(void) {
    char *root = test_mkdtemp("sensingest");
    if (!root) return 1;
    char sdir[1200], fdir[1200], pdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    snprintf(pdir, sizeof pdir, "%s/presence", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_PRESENCE_DIR", pdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_env_set("KEPLER_SENTINEL_MODEL", NULL);
    kl_env_set("KEPLER_DELIBERATOR_MODEL", NULL);
    kl_env_set("KEPLER_SENSOR_MODEL", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    check(add_sensor(&reg, "smoke", "kitchen-smoke", "kitchen", err, sizeof err) == 0 &&
              add_sensor(&reg, "camera", "hall-cam", "hall", err, sizeof err) == 0 &&
              add_sensor(&reg, "speaker", "hall-speaker", "hall", err, sizeof err) == 0 &&
              add_sensor(&reg, "mic", "hall-mic", "hall", err, sizeof err) == 0 &&
              add_sensor(&reg, "speaker", "kitchen-speaker", "kitchen", err, sizeof err) == 0 &&
              sensor_zone_link(&reg, "kitchen", "hall") == 0 &&
              sensors_save(&reg, err, sizeof err) == 0,
          "registry with smoke/camera/speakers/mic and kitchen-hall link saves");
    memset(&reg, 0, sizeof reg);
    check(sensors_load(&reg, err, sizeof err) == 0 && reg.nsensors == 5 &&
              reg.nlinks == 1,
          "registry reloads with five sensors and one zone link");

    SensorPolicyConfig cfg;
    sensor_policy_default(&cfg);
    snprintf(cfg.deliberator.owner_name, sizeof cfg.deliberator.owner_name,
             "Alice");
    cfg.deliberator.require_owner_match = 1;
    cfg.deliberator.mic_capture_sec = 8;

    DeliberatorHooks hooks = { h_speak, h_mic, h_notify };
    long long now = 1900000000000LL;

    // 1) Safety escalation without a user in view: all speakers + contact.
    SensorEvent ev;
    sensor_event_init(&ev, &reg.sensors[0], "contact", "smoke", 0.92f);
    ev.wall_ms = now;
    ev.mono_ms = now;
    snprintf(ev.detail, sizeof ev.detail, "kitchen smoke detector");
    SensorIngestOutcome out;
    HookLog log1;
    memset(&log1, 0, sizeof log1);
    int rc = sensor_ingest_process(&reg, &cfg, &ev, NULL, now, NULL, &hooks,
                                   &log1, &out, err, sizeof err);
    check(rc == 0 && out.escalated && out.sentinel.action == SENTINEL_ESCALATE &&
              !strcmp(out.sentinel.category, "smoke") && out.decision.notify == 1 &&
              out.decision.user_found == 0 && out.model_used == 0,
          "pipeline escalates smoke deterministically before any model");
    check(log1.speaks == 2 && log1.calls == 1 && log1.messages == 1 &&
              log1.mics == 0 && out.deliberator.spoken == 2 &&
              out.deliberator.calls == 1 && out.deliberator.messages == 1,
          "no local user: all speakers announced plus call and message");
    check(strstr(out.decision.message, "smoke") != NULL &&
              strstr(log1.last_text, "smoke") != NULL,
          "deliberator message names the category and reaches hooks");
    SensorEvent recent[8];
    int rn = fast_memory_read(recent, 8, now, err, sizeof err);
    check(rn >= 1 && fast_has_type(recent, rn, "smoke"),
          "escalated root event lands in fast memory");

    // 2) Owner seen by a fresh presence snapshot: nearest speaker + mic.
    PresenceSnapshot ps;
    memset(&ps, 0, sizeof ps);
    ps.camera.active = 1;
    ps.camera.updated_ms = now + 10000;
    snprintf(ps.camera.source, sizeof ps.camera.source, "synthetic");
    ps.nfaces = 1;
    ps.faces[0].track = 1;
    ps.faces[0].known = 1;
    snprintf(ps.faces[0].name, sizeof ps.faces[0].name, "Alice");
    ps.faces[0].score = 0.95f;
    ps.faces[0].match_score = 0.93f;
    ps.faces[0].first_seen_ms = now + 9000;
    ps.faces[0].last_seen_ms = now + 10000;
    SensorEvent wat;
    sensor_event_init(&wat, &reg.sensors[0], "contact", "water", 0.9f);
    wat.wall_ms = now + 10000;
    wat.mono_ms = now + 10000;
    snprintf(wat.detail, sizeof wat.detail, "water leak under the sink");
    SensorIngestOutcome out2;
    HookLog log2;
    memset(&log2, 0, sizeof log2);
    rc = sensor_ingest_process(&reg, &cfg, &wat, &ps, now + 10000, NULL,
                               &hooks, &log2, &out2, err, sizeof err);
    check(rc == 0 && out2.escalated && out2.decision.user_found &&
              out2.decision.user_source == DELIB_USER_PRESENCE &&
              out2.decision.speaker_scope == DELIB_SPEAK_NEAREST &&
              out2.decision.nspeakers == 1 &&
              !strcmp(out2.decision.speakers[0], "kitchen-speaker"),
          "owner presence routes the alert to the nearest kitchen speaker");
    check(out2.decision.mic_capture == 1 &&
              !strcmp(out2.decision.mic, "hall-mic") &&
              out2.decision.mic_seconds == 8 &&
              log2.speaks == 1 && log2.mics == 1 && log2.calls == 0 &&
              log2.messages == 0,
          "owner presence opens the adjacent microphone with no contact calls");

    // 3) Noise and muted sensors are dropped before the deliberator.
    SensorEvent noise;
    sensor_event_init(&noise, &reg.sensors[0], "audio", "noise", 0.9f);
    noise.wall_ms = now + 20000;
    noise.mono_ms = now + 20000;
    SensorIngestOutcome out3;
    HookLog log3;
    memset(&log3, 0, sizeof log3);
    rc = sensor_ingest_process(&reg, &cfg, &noise, NULL, now + 20000, NULL,
                               &hooks, &log3, &out3, err, sizeof err);
    check(rc == 0 && out3.sentinel.action == SENTINEL_DROP && !out3.escalated &&
              log3.speaks == 0 && log3.calls == 0 && log3.mics == 0,
          "noise event is dropped without invoking hooks");
    SensorRegistry muted = reg;
    muted.sensors[0].muted = 1;
    SensorEvent smoke2;
    sensor_event_init(&smoke2, &muted.sensors[0], "contact", "smoke", 0.9f);
    smoke2.wall_ms = now + 21000;
    smoke2.mono_ms = now + 21000;
    SensorIngestOutcome out4;
    rc = sensor_ingest_process(&muted, &cfg, &smoke2, NULL, now + 21000, NULL,
                               &hooks, &log3, &out4, err, sizeof err);
    check(rc == 0 && out4.sentinel.action == SENTINEL_DROP && !out4.escalated,
          "muted smoke sensor is dropped by privacy kill-switch");

    // 4) Inbox: valid event + malformed file drained, files removed, then a
    // duplicate within dedup_window_sec is dropped.
    check(fast_memory_clear(err, sizeof err) == 0, "fast memory cleared");
    long long now2 = now + 100000;
    SensorEvent spill;
    sensor_event_init(&spill, &reg.sensors[0], "contact", "water", 0.88f);
    spill.wall_ms = now2;
    spill.mono_ms = now2;
    snprintf(spill.detail, sizeof spill.detail, "water by the dishwasher");
    check(sensor_ingest_submit(&spill, err, sizeof err) == 0 && inbox_count() == 1,
          "sensor event submitted to the inbox as one JSON file");
    char bad[1300];
    snprintf(bad, sizeof bad, "%s/000-bad.json", sensor_ingest_inbox_dir());
    write_text(bad, "{not valid json");
    check(inbox_count() == 2, "malformed inbox file present before drain");

    SensorIngestOutcome outs[8];
    memset(outs, 0, sizeof outs);
    SensorIngestBatch batch;
    HookLog log4;
    memset(&log4, 0, sizeof log4);
    int drained = sensor_ingest_drain(&reg, &cfg, now2, NULL, &hooks, &log4,
                                      outs, 8, &batch, err, sizeof err);
    check(drained == 1 && batch.processed == 1 && batch.escalated == 1 &&
              batch.bad_files == 1 && batch.dropped == 0 && inbox_count() == 0,
          "inbox drain processes the valid event, removes both files");
    check(outs[0].escalated && !strcmp(outs[0].sentinel.category, "water") &&
              log4.speaks == 2 && log4.calls == 1,
          "drained event escalates through hooks and returns its outcome");
    rn = fast_memory_read(recent, 8, now2, err, sizeof err);
    check(rn >= 1 && fast_has_type(recent, rn, "water"),
          "drained event is recorded in fast memory");

    SensorEvent dup;
    sensor_event_init(&dup, &reg.sensors[0], "contact", "water", 0.88f);
    dup.wall_ms = now2;
    dup.mono_ms = now2;
    check(sensor_ingest_submit(&dup, err, sizeof err) == 0,
          "second water event queued within the dedup window");
    SensorIngestBatch batch2;
    drained = sensor_ingest_drain(&reg, &cfg, now2, NULL, &hooks, &log4, NULL,
                                  0, &batch2, err, sizeof err);
    check(drained == 1 && batch2.processed == 1 && batch2.dropped == 1 &&
              batch2.escalated == 0 && inbox_count() == 0,
          "duplicate safety event inside dedup window is dropped");

    // 5) Daemon tick integration: loads registry/policy, drains inbox, calls
    // the escalation sink and still consolidates episodes.
    long long now3 = now2 + 1000000;
    SensorEvent fire;
    sensor_event_init(&fire, &reg.sensors[0], "contact", "fire", 0.97f);
    fire.wall_ms = now3;
    fire.mono_ms = now3;
    snprintf(fire.detail, sizeof fire.detail, "flames in kitchen");
    check(sensor_ingest_submit(&fire, err, sizeof err) == 0,
          "fire event queued for daemon tick");
    SinkLog sink;
    memset(&sink, 0, sizeof sink);
    SensorIngestBatch dbatch;
    HookLog log5;
    memset(&log5, 0, sizeof log5);
    char *terr = NULL;
    rc = schedule_daemon_sensors_tick_ex(now3, NULL, NULL, &hooks, &log5,
                                         test_sink, &sink, &dbatch, &terr);
    if (terr) free(terr);
    check(rc == 0 && dbatch.processed == 1 && dbatch.escalated == 1 &&
              sink.calls == 1 && sink.last.escalated &&
              !strcmp(sink.last.sentinel.category, "fire") &&
              log5.speaks == 2 && log5.calls == 1 && log5.messages == 1,
          "daemon sensor tick drains inbox, escalates and notifies sink");
    check(inbox_count() == 0, "daemon tick leaves the inbox empty");

    test_rmtree(root);
    free(root);
    if (fails) printf("test_sensor_ingest: FAILED (%d)\n", fails);
    else puts("test_sensor_ingest: OK");
    return fails ? 1 : 0;
}
