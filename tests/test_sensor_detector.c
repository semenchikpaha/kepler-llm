// test_sensor_detector — live camera presence + microphone energy detectors:
// ring tailing without replay/duplicates, speech/anomaly state machine,
// cooldown, policy kill-switch (muted/disabled/private), inbox envelopes.
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "presence.h"
#include "sensor_detector.h"
#include "sensor_event.h"
#include "sensor_ingest.h"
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

static int inbox_count(void) {
    KlDirList list;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) != 0)
        return 0;
    int n = (int)list.count;
    kl_dir_list_free(&list);
    return n;
}

static void inbox_clear(void) {
    KlDirList list;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) != 0)
        return;
    for (size_t i = 0; i < list.count; i++) {
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", sensor_ingest_inbox_dir(),
                 list.names[i]);
        remove(path);
    }
    kl_dir_list_free(&list);
}

static int inbox_first_type(char *type, size_t cap, char *detail, size_t dcap) {
    KlDirList list;
    int ok = 0;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) != 0)
        return 0;
    if (list.count > 0) {
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", sensor_ingest_inbox_dir(),
                 list.names[0]);
        char *text = NULL;
        size_t len = 0;
        char err[128] = "";
        SensorEvent ev;
        memset(&ev, 0, sizeof ev);
        if (kl_atrest_read_file(path, 65536, 1, &text, &len, err,
                                sizeof err) == 0 &&
            sensor_event_from_json(text, len, &ev) == 0) {
            snprintf(type, cap, "%s", ev.type);
            if (detail && dcap) snprintf(detail, dcap, "%s", ev.detail);
            ok = 1;
        }
        free(text);
    }
    kl_dir_list_free(&list);
    return ok;
}

int main(void) {
    char *root = test_mkdtemp("sensordet");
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
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    check(add_sensor(&reg, "camera", "hall-cam", "hall", err, sizeof err) == 0 &&
              add_sensor(&reg, "mic", "hall-mic", "hall", err, sizeof err) == 0 &&
              add_sensor(&reg, "mic", "bath-mic", "bath", err, sizeof err) == 0 &&
              sensors_save(&reg, err, sizeof err) == 0,
          "registry with camera + two mics saves");
    memset(&reg, 0, sizeof reg);
    check(sensors_load(&reg, err, sizeof err) == 0 && reg.nsensors == 3,
          "registry reloads");

    // 1) Kind matching and policy kill-switch.
    check(sensor_detector_find_sensor(&reg, "camera") == 0 &&
              sensor_detector_find_sensor(&reg, "mic") == 1,
          "camera/mic lookup resolves the matching sensor");
    check(sensor_detector_find_sensor(&reg, "smoke") == -1,
          "missing sensor kind is treated as opt-in disabled");
    SensorRegistry muted = reg;
    muted.sensors[1].muted = 1;
    check(sensor_detector_find_sensor(&muted, "mic") == 2 &&
              sensor_detector_find_any(&muted, "mic") == 1,
          "muted mic is skipped in favor of the next enabled sensor");
    muted.sensors[2].disabled = 1;
    check(sensor_detector_find_sensor(&muted, "mic") == -1,
          "all muted/disabled mics yield no target");
    SensorRegistry priv = reg;
    snprintf(priv.sensors[0].private_zones,
             sizeof priv.sensors[0].private_zones, "hall");
    check(sensor_detector_find_sensor(&priv, "camera") == -1 &&
              sensor_detector_find_any(&priv, "camera") == 0,
          "private-zone camera is skipped by the detector");

    // 2) Presence tailing: anchor on current tail, then only new events.
    check(presence_event_add("person_entered", "Old", "owner", 1) == 0 &&
              presence_event_add("person_left", "Old", "owner", 1) == 0,
          "seed two stale presence events");
    SensorDetectorState st;
    sensor_detector_state_init(&st);
    long long now = 1800000000000LL;
    check(sensor_detector_poll_presence(&reg, &st, now, err, sizeof err) == 0 &&
              inbox_count() == 0,
          "first poll anchors on the newest event without replaying");
    check(presence_event_add("person_entered", "", "", 4) == 0 &&
              presence_event_add("face_recognized", "Alice", "owner", 4) == 0,
          "append person_entered + face_recognized");
    int n = sensor_detector_poll_presence(&reg, &st, now + 1000, err,
                                          sizeof err);
    check(n == 2 && inbox_count() == 2,
          "poll submits one SensorEvent per new presence event");
    char type[64] = "", detail[256] = "";
    check(inbox_first_type(type, sizeof type, detail, sizeof detail) == 1 &&
              (!strcmp(type, "person_entered") ||
               !strcmp(type, "face_recognized")),
          "queued envelope carries the mapped presence type");
    check(sensor_detector_poll_presence(&reg, &st, now + 2000, err,
                                        sizeof err) == 0 &&
              inbox_count() == 2,
          "second poll does not duplicate already submitted events");
    inbox_clear();

    SensorRegistry cam_muted = reg;
    cam_muted.sensors[0].muted = 1;
    check(presence_event_add("person_entered", "Bob", "guest", 7) == 0,
          "append an event while the camera is muted");
    check(sensor_detector_poll_presence(&cam_muted, &st, now + 3000, err,
                                        sizeof err) == 0 &&
              inbox_count() == 0,
          "muted camera submits nothing for new presence events");
    check(presence_event_add("person_left", "Bob", "guest", 7) == 0,
          "append an event after unmuting");
    n = sensor_detector_poll_presence(&reg, &st, now + 4000, err, sizeof err);
    check(n == 1 && inbox_count() == 1,
          "cursor is not left behind by muted polls");
    inbox_clear();

    // 3) Microphone energy VAD: speech on voiced run, re-arm after hang,
    // anomaly once per cooldown, no mic sensor => silent.
    short loud[320], quiet[320], burst[320];
    memset(loud, 0, sizeof loud);
    memset(quiet, 0, sizeof quiet);
    memset(burst, 0, sizeof burst);
    for (int i = 0; i < 320; i++) {
        loud[i] = (short)((i % 2) ? 500 : -500);
        burst[i] = (short)((i % 2) ? 12000 : -12000);
    }
    SensorDetectorState mst;
    sensor_detector_state_init(&mst);
    long long t = now + 100000;
    int total = 0;
    for (int i = 0; i < 12; i++) {
        int r = sensor_detector_feed_pcm(&reg, &mst, loud, 320, 16000,
                                         t + i * 20, err, sizeof err);
        if (r < 0) total = -1;
        else if (total >= 0) total += r;
    }
    check(total == 1 && inbox_count() == 1,
          "voiced PCM run emits exactly one speech event");
    check(inbox_first_type(type, sizeof type, detail, sizeof detail) == 1 &&
              !strcmp(type, "speech"),
          "speech envelope has type speech");
    inbox_clear();
    for (int i = 0; i < 12; i++)
        total += sensor_detector_feed_pcm(&reg, &mst, loud, 320, 16000,
                                          t + 300 + i * 20, err, sizeof err);
    check(total == 1 && inbox_count() == 0,
          "continuing utterance without hang stays one event");
    for (int i = 0; i < 45; i++)
        total += sensor_detector_feed_pcm(&reg, &mst, quiet, 320, 16000,
                                          t + 600 + i * 20, err, sizeof err);
    int r2 = 0;
    for (int i = 0; i < 12; i++) {
        int r = sensor_detector_feed_pcm(&reg, &mst, loud, 320, 16000,
                                         t + 2000 + i * 20, err, sizeof err);
        if (r > 0) r2 += r;
    }
    check(r2 == 1 && inbox_count() == 1,
          "utterance re-arms after the hang window");
    inbox_clear();

    SensorDetectorState ast;
    sensor_detector_state_init(&ast);
    check(sensor_detector_feed_pcm(&reg, &ast, burst, 320, 16000, t + 5000,
                                   err, sizeof err) == 1 &&
              inbox_count() == 1 &&
              inbox_first_type(type, sizeof type, detail, sizeof detail) == 1 &&
              !strcmp(type, "sound_anomaly"),
          "loud burst submits sound_anomaly");
    inbox_clear();
    for (int i = 0; i < 45; i++)
        sensor_detector_feed_pcm(&reg, &ast, quiet, 320, 16000,
                                 t + 5020 + i * 20, err, sizeof err);
    check(sensor_detector_feed_pcm(&reg, &ast, burst, 320, 16000, t + 8000,
                                   err, sizeof err) == 0 &&
              inbox_count() == 0,
          "anomaly is rate-limited by its cooldown");
    SensorRegistry mic_muted = reg;
    mic_muted.sensors[1].muted = 1;
    mic_muted.sensors[2].disabled = 1;
    check(sensor_detector_feed_pcm(&mic_muted, &ast, burst, 320, 16000,
                                   t + 25000, err, sizeof err) == 0 &&
              inbox_count() == 0,
          "muted mic submits nothing");

    test_rmtree(root);
    free(root);
    if (fails) printf("test_sensor_detector: FAILED (%d)\n", fails);
    else puts("test_sensor_detector: OK");
    return fails ? 1 : 0;
}
