// test_sensor — sensor registry, zone graph, event envelope and fast/episodic
// memory with TTL, ring trimming, forgetting and at-rest encryption.
#include "fast_memory.h"
#include "agent_tools_internal.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_registry.h"
#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static char *read_raw(const char *path, size_t *len_out) {
    char *s = NULL;
    size_t len = 0;
    char err[128] = "";
    if (kl_file_read_all(path, 4u << 20, 0, &s, &len, err, sizeof err) != 0)
        return NULL;
    if (len_out) *len_out = len;
    return s;
}

static int contains(const char *hay, size_t n, const char *needle) {
    size_t m = strlen(needle);
    if (m == 0) return 1;
    if (n < m) return 0;
    for (size_t i = 0; i + m <= n; i++)
        if (!memcmp(hay + i, needle, m)) return 1;
    return 0;
}

int main(void) {
    char *root = test_mkdtemp("sensor");
    if (!root) {
        fprintf(stderr, "test_sensor: temp dir failed\n");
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
    check(sensors_load(&reg, err, sizeof err) == 0 && reg.nsensors == 0,
          "missing registry loads as empty");
    check(agent_path_is_sensitive(sensors_path()) &&
              agent_path_is_sensitive(fast_memory_path()),
          "direct agent file tools treat sensor/fast stores as sensitive");

    SensorInfo hall = {0};
    snprintf(hall.kind, sizeof hall.kind, "camera");
    snprintf(hall.alias, sizeof hall.alias, "hall-cam");
    snprintf(hall.zone, sizeof hall.zone, "hall");
    snprintf(hall.caps, sizeof hall.caps, "video,1080p");
    hall.raw_ttl_sec = 300;
    int ihall = sensor_add(&reg, &hall, err, sizeof err);
    check(ihall == 0 && hall.sensor_id[0] &&
              !strncmp(hall.sensor_id, "s-", 2),
          "add sensor generates stable sensor_id");

    SensorInfo mic = {0};
    snprintf(mic.kind, sizeof mic.kind, "MIC");
    snprintf(mic.alias, sizeof mic.alias, "hall-mic");
    snprintf(mic.zone, sizeof mic.zone, "Hall");
    int imic = sensor_add(&reg, &mic, err, sizeof err);
    check(imic == 1 && !strcmp(reg.sensors[imic].kind, "mic") &&
              !strcmp(reg.sensors[imic].zone, "Hall"),
          "sensor kind is canonicalized and zone kept");

    SensorInfo cook = {0};
    snprintf(cook.kind, sizeof cook.kind, "camera");
    snprintf(cook.alias, sizeof cook.alias, "kitchen-cam");
    snprintf(cook.zone, sizeof cook.zone, "kitchen");
    int icook = sensor_add(&reg, &cook, err, sizeof err);
    SensorInfo door = {0};
    snprintf(door.kind, sizeof door.kind, "door");
    snprintf(door.alias, sizeof door.alias, "kitchen-door");
    snprintf(door.zone, sizeof door.zone, "kitchen");
    int idoor = sensor_add(&reg, &door, err, sizeof err);
    check(icook == 2 && idoor == 3, "multiple sensors of mixed kinds added");

    SensorInfo bed = {0};
    snprintf(bed.kind, sizeof bed.kind, "camera");
    snprintf(bed.alias, sizeof bed.alias, "bed-cam");
    snprintf(bed.zone, sizeof bed.zone, "bedroom");
    snprintf(bed.private_zones, sizeof bed.private_zones, "bedroom");
    bed.raw_ttl_sec = 60;
    int ibed = sensor_add(&reg, &bed, err, sizeof err);
    check(ibed == 4, "private-zone sensor added");

    SensorInfo bad = {0};
    snprintf(bad.kind, sizeof bad.kind, "not valid!");
    snprintf(bad.alias, sizeof bad.alias, "bad");
    check(sensor_add(&reg, &bad, err, sizeof err) < 0,
          "invalid sensor kind rejected");

    SensorInfo dup = reg.sensors[0];
    check(sensor_add(&reg, &dup, err, sizeof err) < 0,
          "duplicate sensor_id rejected");

    check(sensor_zone_link(&reg, "hall", "kitchen") == 0 &&
              sensor_zone_link(&reg, "kitchen", "hall") == 1,
          "zone adjacency is undirected and deduplicated");
    int nb[8];
    int nn = sensor_neighbors(&reg, hall.sensor_id, nb, 8);
    int has_mic = 0, has_cook = 0, has_door = 0, has_bed = 0, has_self = 0;
    for (int i = 0; i < nn; i++) {
        if (nb[i] == imic) has_mic = 1;
        if (nb[i] == icook) has_cook = 1;
        if (nb[i] == idoor) has_door = 1;
        if (nb[i] == ibed) has_bed = 1;
        if (nb[i] == ihall) has_self = 1;
    }
    check(nn == 3 && has_mic && has_cook && has_door && !has_bed && !has_self,
          "neighbors include same/adjacent zones, exclude self/far");
    check(sensor_find(&reg, "HALL-CAM") == ihall &&
              sensor_find(&reg, "missing") == -1,
          "find by id or case-insensitive alias");

    check(sensor_is_muted(&reg.sensors[ibed], "bedroom") &&
              !sensor_allows_raw(&reg.sensors[ibed], "bedroom") &&
              sensor_zone_is_private(&reg.sensors[ibed], "BEDROOM"),
          "private zone blocks capture and raw retention");
    check(!sensor_is_muted(&reg.sensors[ihall], "hall") &&
              sensor_allows_raw(&reg.sensors[ihall], "hall"),
          "normal sensor allows capture/raw in its zone");

    check(sensors_save(&reg, err, sizeof err) == 0,
          "registry saves transparently");
    SensorRegistry reg2;
    check(sensors_load(&reg2, err, sizeof err) == 0 &&
              reg2.nsensors == reg.nsensors && reg2.nlinks == 1 &&
              !strcmp(reg2.sensors[ihall].sensor_id, hall.sensor_id) &&
              reg2.sensors[ihall].raw_ttl_sec == 300 &&
              reg2.sensors[ibed].private_zones[0] &&
              sensor_neighbors(&reg2, "hall-cam", nb, 8) == 3,
          "registry roundtrip keeps ids, policy and zone graph");
    reg = reg2;

    reg.sensors[ihall].muted = 1;
    check(sensor_is_muted(&reg.sensors[ihall], "hall") &&
              !sensor_allows_raw(&reg.sensors[ihall], "hall"),
          "mute works as a kill-switch for events and raw");
    reg.sensors[ihall].muted = 0;

    sensor_mark_seen(&reg.sensors[ihall], 123456, "degraded");
    check(reg.sensors[ihall].last_seen_ms == 123456 &&
              !strcmp(reg.sensors[ihall].health, "degraded"),
          "mark_seen updates health and last_seen");

    SensorEvent ev;
    sensor_event_init(&ev, &reg.sensors[ihall], "video", "motion", 1.7f);
    check(!strncmp(ev.event_id, "evt-", 4) &&
              !strcmp(ev.sensor_id, reg.sensors[ihall].sensor_id) &&
              !strcmp(ev.zone, "hall") && ev.wall_ms > 0 && ev.mono_ms >= 0 &&
              ev.confidence == 1.0f && ev.ttl_sec == SENSOR_EVENT_DEFAULT_TTL_SEC,
          "event_init fills source, times, confidence and default TTL");
    check(sensor_event_set_raw(&ev, &reg.sensors[ihall], "raw://hall/1.mp4",
                               0) == 0 &&
              ev.raw_expires_ms > ev.wall_ms,
          "raw reference accepted under sensor raw policy");
    SensorEvent bedev;
    sensor_event_init(&bedev, &reg.sensors[ibed], "video", "motion", 0.5f);
    check(sensor_event_set_raw(&bedev, &reg.sensors[ibed], "raw://bed/1",
                               0) < 0 &&
              !bedev.raw_ref[0] &&
              sensor_event_allowed(&reg, &bedev) == 0,
          "private zone refuses raw reference and event emission");
    check(sensor_event_allowed(&reg, &ev) == 1,
          "normal sensor event allowed by policy");

    snprintf(ev.detail, sizeof ev.detail, "person in hall, conf 0.9");
    ev.seq = 7;
    ev.frame_id = 42;
    char note[256];
    int nlen = sensor_event_prompt_note(&reg, &ev, note, sizeof note);
    check(nlen > 0 && strstr(note, "camera \"hall-cam\"") &&
              strstr(note, "(hall)") && strstr(note, "[motion]") &&
              strstr(note, "person in hall"),
          "prompt note labels the sensor source and zone");

    char *js = sensor_event_to_json(&ev);
    SensorEvent ev2;
    check(js && sensor_event_from_json(js, strlen(js), &ev2) == 0 &&
              !strcmp(ev2.event_id, ev.event_id) &&
              !strcmp(ev2.sensor_id, ev.sensor_id) &&
              !strcmp(ev2.type, ev.type) && ev2.seq == 7 &&
              ev2.frame_id == 42 && ev2.confidence == ev.confidence &&
              !strcmp(ev2.raw_ref, ev.raw_ref) &&
              ev2.raw_expires_ms == ev.raw_expires_ms &&
              ev2.ttl_sec == ev.ttl_sec,
          "event envelope JSON roundtrip preserves all fields");
    free(js);
    char *broken = strdup("{\"sensor_id\":\"x\"}");
    check(broken && sensor_event_from_json(broken, strlen(broken), &ev2) != 0,
          "event parser rejects incomplete envelopes");
    free(broken);

    // ---- fast memory: TTL, ring, forget, purge ----------------------------
    fast_memory_clear(err, sizeof err);
    SensorEvent e1, e2, e3;
    sensor_event_init(&e1, &reg.sensors[ihall], "video", "motion", 0.5f);
    sensor_event_init(&e2, &reg.sensors[idoor], "contact", "door_open", 0.9f);
    sensor_event_init(&e3, &reg.sensors[icook], "video", "water", 0.8f);
    long long now = kl_real_ms();
    e1.wall_ms = now - 50000; e1.ttl_sec = 10;   // already expired
    e2.wall_ms = now;         e2.ttl_sec = 3600;
    e3.wall_ms = now;         e3.ttl_sec = 60;
    snprintf(e2.detail, sizeof e2.detail, "door opened");
    check(fast_memory_add(&e1, 0, err, sizeof err) == 0 &&
              fast_memory_add(&e2, 0, err, sizeof err) == 0 &&
              fast_memory_add(&e3, 0, err, sizeof err) == 0,
          "fast memory appends events");
    SensorEvent got[8];
    int n = fast_memory_read(got, 8, now, err, sizeof err);
    check(n == 2 && !strcmp(got[0].type, "door_open") &&
              !strcmp(got[1].type, "water"),
          "expired TTL events are not returned; order is oldest first");
    n = fast_memory_read(got, 1, now, err, sizeof err);
    check(n == 1 && !strcmp(got[0].type, "water"),
          "read returns the newest `max` events");
    int removed = -1;
    check(fast_memory_purge(now + 3600 * 1000 + 10, &removed, err,
                            sizeof err) == 0 &&
              removed == 2 && fast_memory_read(got, 8, now, err, sizeof err) == 0,
          "purge removes expired events from disk");
    SensorEvent invalid = {0};
    check(fast_memory_add(&invalid, 0, err, sizeof err) < 0,
          "event without source/type rejected");

    // Ring trimming from a full pre-built store (one add drops the oldest).
    KlBuf full = {0};
    kl_buf_addf(&full, "{\"schema\":%d,\"events\":[", FAST_MEMORY_SCHEMA);
    for (int i = 0; i < FAST_MEMORY_MAX_EVENTS; i++) {
        SensorEvent x;
        sensor_event_init(&x, &reg.sensors[ihall], "video", "tick", 0.2f);
        x.seq = (unsigned long long)i;
        x.wall_ms = now;
        x.ttl_sec = 3600;
        char *xj = sensor_event_to_json(&x);
        if (i) kl_buf_s(&full, ",");
        kl_buf_s(&full, xj);
        free(xj);
    }
    kl_buf_s(&full, "]}");
    char *made = kl_strndup(full.p, full.n);
    kl_buf_free(&full);
    {
        FILE *f = fopen(fast_memory_path(), "wb");
        if (f) { fputs(made, f); fclose(f); }
    }
    free(made);
    SensorEvent newest;
    sensor_event_init(&newest, &reg.sensors[ihall], "video", "tick", 0.3f);
    newest.seq = 999;
    newest.wall_ms = now;
    check(fast_memory_add(&newest, 3600, err, sizeof err) == 0,
          "add to full ring succeeds");
    SensorEvent *ring = calloc(FAST_MEMORY_MAX_EVENTS + 8, sizeof *ring);
    n = ring ? fast_memory_read(ring, FAST_MEMORY_MAX_EVENTS + 8, now, err,
                                sizeof err)
             : -1;
    check(n == FAST_MEMORY_MAX_EVENTS && ring[0].seq == 1 &&
              ring[n - 1].seq == 999,
          "ring keeps the newest max events and drops the oldest");
    free(ring);

    removed = -1;
    check(fast_memory_forget(NULL, "tick", NULL, &removed, err,
                             sizeof err) == 0 &&
              removed == FAST_MEMORY_MAX_EVENTS &&
              fast_memory_read(got, 8, now, err, sizeof err) == 0,
          "forget by type removes matching events");

    fast_memory_add(&e2, 3600, err, sizeof err);
    fast_memory_add(&e3, 3600, err, sizeof err);
    removed = -1;
    check(fast_memory_forget(reg.sensors[idoor].sensor_id, NULL, NULL,
                             &removed, err, sizeof err) == 0 &&
              removed == 1 &&
              fast_memory_read(got, 8, now, err, sizeof err) == 1 &&
              !strcmp(got[0].type, "water"),
          "forget by sensor_id leaves other sensors");
    check(fast_memory_clear(err, sizeof err) == 0 &&
              fast_memory_read(got, 8, now, err, sizeof err) == 0,
          "clear wipes the fast memory store");

    // ---- at-rest encryption of registry and fast memory -------------------
    const char *pass = "sensor at-rest passphrase";
    kl_env_set("KEPLER_ATREST_PASSPHRASE", pass);
    kl_atrest_clear_session();
    check(sensors_save(&reg, err, sizeof err) == 0 &&
              kl_atrest_file_is_encrypted(sensors_path()) == 1,
          "registry is encrypted when a passphrase is active");
    size_t rawlen = 0;
    char *raw = read_raw(sensors_path(), &rawlen);
    check(raw && !contains(raw, rawlen, "hall-cam") &&
              contains(raw, rawlen, "KEPLER-ATREST-V1"),
          "encrypted registry has no plaintext alias");
    free(raw);

    snprintf(e2.detail, sizeof e2.detail, "secret marker event");
    check(fast_memory_add(&e2, 3600, err, sizeof err) == 0 &&
              kl_atrest_file_is_encrypted(fast_memory_path()) == 1,
          "fast memory is encrypted when a passphrase is active");
    raw = read_raw(fast_memory_path(), &rawlen);
    check(raw && !contains(raw, rawlen, "secret marker") &&
              contains(raw, rawlen, "KEPLER-ATREST-V1"),
          "encrypted fast memory has no plaintext detail");
    free(raw);
    check(fast_memory_read(got, 8, now, err, sizeof err) == 1 &&
              !strcmp(got[0].detail, "secret marker event") &&
              sensors_load(&reg2, err, sizeof err) == 0 &&
              !strcmp(reg2.sensors[ihall].alias, "hall-cam"),
          "correct passphrase decrypts both stores");

    kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong passphrase");
    kl_atrest_clear_session();
    check(fast_memory_read(got, 8, now, err, sizeof err) < 0 &&
              sensors_load(&reg2, err, sizeof err) < 0,
          "wrong passphrase refuses both stores");
    kl_env_set("KEPLER_ATREST_PASSPHRASE", pass);
    kl_atrest_clear_session();

    raw = read_raw(fast_memory_path(), &rawlen);
    char *ct = raw ? strstr(raw, "ct=") : NULL;
    if (ct) ct[3] = ct[3] == 'A' ? 'B' : 'A';
    if (raw) {
        FILE *f = fopen(fast_memory_path(), "wb");
        if (f) { fputs(raw, f); fclose(f); }
    }
    free(raw);
    check(fast_memory_read(got, 8, now, err, sizeof err) < 0,
          "tampered fast memory fails authentication");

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
